#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include "framework.h"
#include "IRPFFmpeg.h"
#include "compact_mode.h"
#include "cover_art.h"
#include "eq_window.h"
#include "file_recording.h"
#include "language_manager.h"
#include "local_play.h"
#include "resource.h"
#include "ui_icons.h"

#include <windowsx.h> 
#include <commctrl.h> 
#include <shellapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>
#include <string>
#include <string_view>
#include <memory>
#include <map>
#include <unordered_map>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <condition_variable>
#include <utility>
#include <ctime>
#include <cstdarg>
#include <cctype>
#include <cwctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <wininet.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <shlwapi.h> // Для PathCombine

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "UxTheme.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "msimg32.lib")
#pragma comment(lib, "shell32.lib")

const int MAX_RECONNECT_ATTEMPTS = 3;
const int RECONNECT_DELAY_MS = 2000;
const wchar_t MAIN_WINDOW_TITLE[] = L"IRPffmpeg v2.2.0.0";

#define ID_TIMER_METADATA 4
#define IDT_COVER_RESTORE 5
#define IDT_TRACK_TOAST_HIDE 6
static constexpr UINT_PTR kMissingLocalTrackTimer = 8;
static constexpr UINT kMissingLocalTrackNoticeMs = 5000;
static constexpr UINT kTrayIconId = 1;
static constexpr int kTrackToastSize = 400;
static constexpr int kTrackToastMargin = 18;
static constexpr BYTE kTrackToastLayeredAlpha = 255;
static constexpr UINT kTrackToastHideDelayMs = 5000;
static constexpr DWORD kDwmWindowCornerPreferenceAttribute = 33;
static constexpr DWORD kDwmBorderColorAttribute = 34;
static constexpr int kDwmCornerRound = 2; // DWMWCP_ROUND
static const wchar_t TRACK_TOAST_CLASS[] = L"IRPFFmpegTrackToast";
static const wchar_t TRACK_TOAST_TEXT_CLASS[] = L"IRPFFmpegTrackToastText";
// ------------------------------- 
// Global UI Handles
// ------------------------------- 
HWND g_hMainWnd = NULL;
HWND g_hCoverArt = NULL;
HWND g_hPlaylist = NULL;
HWND g_hHistory = NULL;
HWND g_hStatic = NULL;
HBRUSH g_hbrBlack = nullptr;
HWND g_hBtnPlayPause, g_hBtnStop, g_hBtnOpen, g_hBtnPrev, g_hBtnNext;
HWND g_hVolumeButton;
HWND g_hLabelVolume, g_hLabelTreble, g_hLabelBass;
HWND g_hNowPlayingBar = NULL;

// ------------------------------- 
// Global variables for Audio Logic
// ------------------------------- 
std::atomic<bool> running(false);
std::atomic_bool g_suppressFfmpegDecoderLog(false);
std::atomic_bool g_audioStreamInfoAllowed(false);
std::atomic_bool g_enableDebugLogFile(false);// true - включить логирование в файл debug_log.txt, false - отключить
std::string current_metadata;
std::mutex metadata_mutex;
std::mutex g_coverFileMutex;
struct FluentHistoryEntry {
    std::wstring title;
    wchar_t time[6];
};
static std::vector<FluentHistoryEntry> g_fluentHistory;

std::thread g_playbackControlThread;

int reconnect_attempts = 0;
AVFormatContext* formatCtx = nullptr;
AVCodecContext* codecCtx = nullptr;
AVFilterGraph* filterGraph = nullptr;
AVFilterContext* filter_abuf = nullptr;
AVFilterContext* filter_aeq = nullptr;
AVFilterContext* filter_avol = nullptr;
AVFilterContext* filter_asink = nullptr;
std::atomic<float> current_volume(0.5f);
std::atomic<float> current_eq_gain(10.0f);
std::atomic<float> current_eq_gain_bass(2.0f);
std::atomic<unsigned long> g_playbackGeneration(0);
static unsigned long g_trackMetadataGeneration = 0;
static unsigned long g_stationArtworkGeneration = 0;
static std::wstring g_displayedStationArtworkUrl;
bool g_enableStereoWidth = true;
bool g_enableSpeechIntelligibilityCompressor = false;
bool g_enableLufsGainNormalizer = true;
bool g_enableLocalPreGain = true;
bool g_enableExciter = true;
bool g_enableDeepBass = true;
bool g_enableLimiterGainRider = false;
bool g_enableIcyStationNameUpdates = true;
bool g_minimizeToTray = true;
bool g_showTrackToast = true;
bool g_compactModeAlwaysOnTop = true;
bool g_compactModeWithoutSpectrum = false;
bool g_compactModePositionSaved = false;
int g_compactModeX = 0;
int g_compactModeY = 0;
bool g_trackToastPositionSaved = false;
int g_trackToastX = 0;
int g_trackToastY = 0;
int g_stereoWidthPercent = 15;
std::thread g_playbackThread;
std::string g_currentUrl;

std::atomic_bool g_quit_flag(false);

std::atomic<bool> g_playbackThreadRunning(false);

enum class PlaybackRequestKind { Radio, Local, Stop };
struct PlaybackRequest {
    PlaybackRequestKind kind = PlaybackRequestKind::Stop;
    unsigned long generation = 0;
    std::string url;
    std::wstring path;
    int64_t startMs = 0;
    bool retainTrackInfo = false;
    std::shared_ptr<LocalTrackPreGain> preGain;
    HWND localCoverDialog = nullptr;
    unsigned long stopTargetGeneration = 0;
};
static std::vector<PlaybackRequest> g_controlVector;
static std::mutex ControlVectorMutex;
static std::atomic<bool> g_controlThreadRunning(false);
static std::mutex g_stopPlaybackMutex;

// -------------------------------
static HFONT hListboxFont = NULL; // Font for listbox items
static HIMAGELIST g_hMediaRowHeightImageList = nullptr;
static HIMAGELIST g_hCatalogRowHeightImageList = nullptr;
const int TITLE_HEIGHT = 0;

bool rec_is_flac = false;

struct RadioPlaylist {
    std::vector<PlaylistItem> stations;
    std::wstring selectedUrl;
    PlaylistFileText text;
    BY_HANDLE_FILE_INFORMATION version{};
    unsigned revision = 0;
    bool loaded = false;
    bool loading = false;
    bool unavailable = false;
};
struct PlaylistPathLess {
    bool operator()(const std::wstring& left, const std::wstring& right) const
    {
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};
struct RadioStationRef {
    std::wstring playlistPath, url;
    int rowHint = -1;
};
static std::map<std::wstring, RadioPlaylist, PlaylistPathLess> g_stationPlaylists;
static std::vector<std::wstring> g_stationPlaylistPaths;
static std::wstring g_openStationPlaylist;
static std::wstring g_lastStationPlaylist;
static std::wstring g_restoreStationPlaylistPath;
static RadioStationRef g_activeRadio, g_previousRadio;
static PlaylistItem g_activeRadioFallback;
static unsigned g_stationPlaylistRevision = 0;

struct PlaylistLoadRequest {
    std::wstring path;
    unsigned revision = 0;
};
struct PlaylistLoadResult : PlaylistLoadRequest {
    BY_HANDLE_FILE_INFORMATION version{};
    std::vector<PlaylistItem> stations;
    PlaylistFileText text;
    bool readable = false;
};
static std::thread g_stationPlaylistLoader;
static std::mutex g_stationPlaylistLoadMutex;
static std::condition_variable g_stationPlaylistLoadWake;
static std::deque<PlaylistLoadRequest> g_stationPlaylistLoadJobs;
static std::vector<PlaylistLoadResult> g_stationPlaylistLoadResults;
static bool g_stationPlaylistLoaderStopping = false;

struct PlaylistNameResolvedPayload {
    std::wstring path, url, name;
    unsigned revision = 0;
};
static std::thread g_playlistNameResolveThread;
static std::mutex g_playlistNameMutex;
static std::condition_variable g_playlistNameWake;
static std::deque<PlaylistNameResolvedPayload> g_playlistNameJobs;
static bool g_playlistNamesStopping = false;
static std::mutex g_ffmpegStatusMutex;
static std::string g_lastFfmpegStatusRaw;
static std::string g_lastFfmpegLogRaw;
static std::wstring g_nowPlayingTitle;
static bool g_localMode = false;
static bool g_localInProgress = false;
static bool g_localAutoAdvance = false;
static bool g_localAdvanceOnError = false;
static auto g_localQueue = std::make_shared<LocalTrackQueue>();
struct PlayedLocalTrack {
    std::wstring path;
    std::shared_ptr<LocalTrackQueue> queue;
};
static PlayedLocalTrack g_lastPlayedLocal, g_previousPlayedLocal;
static LocalTrackInfo g_localNowPlaying;
static bool g_localTrackInfoReady = false;
static std::shared_ptr<LocalTrackPreGain> g_localTrackPreGain;
static std::optional<double> g_localPreGainDb;
static unsigned long g_localGeneration = 0;
static int g_localElapsedSeconds = 0;
static int64_t g_localPositionMs = 0;

struct LocalBrowseRow {
    std::wstring path, name;
    bool isFolder = false;
    LocalTrackInfo info;
    bool probed = false;
};
static std::wstring g_openLocalFolder;
static std::vector<LocalBrowseRow> g_localRows;
static std::unordered_map<std::wstring, size_t> g_localRowByPath;
static std::deque<size_t> g_localThumbnailOrder;
static std::vector<std::wstring> g_unavailableLocalFolders;
static unsigned g_localFolderRevision = 0;
static bool g_localFolderLoading = false;
static bool g_localFolderRefreshing = false;
enum class LocalFolderRestore { Pending, Loading, Done };
static LocalFolderRestore g_localFolderRestore = LocalFolderRestore::Pending;
static std::wstring g_restoreLocalFolder, g_restoreLocalTrack;
static int g_localProbeTop = -1;
static std::wstring g_localFolderSelection;
static std::wstring g_localPathToSelect;
static std::wstring g_missingLocalTrackName;
static std::wstring g_nowPlayingStatus = L"Остановлено";
static std::wstring g_nowPlayingStreamInfo;
static std::wstring g_nowPlayingElapsed;
static std::wstring g_limiterRiderStatus;
static std::wstring g_lufsNormalizerStatus;
static bool g_isReallyExiting = false;
static bool g_trayIconAdded = false;
static bool g_isInTray = false;
static bool g_trayHideBalloonShown = false;
static bool g_restoringFromTray = false;
static bool g_minimizeToTrayFromCaptionButton = false;
static HICON g_hAppIconBig = nullptr;
static HICON g_hAppIconSmall = nullptr;
static HWND g_hTrackToast = nullptr;
static HWND g_hTrackToastText = nullptr;
static std::wstring g_trackToastTitle;
static SDL_Window* g_trackToastSdlWindow = nullptr;
static SDL_Renderer* g_trackToastRenderer = nullptr;
static bool g_trackToastUsesDwmBorder = false;
static bool g_trackToastDragging = false;
static POINT g_trackToastDragOffset = {};
static UINT g_wmTaskbarCreated = 0;
static void SetupMainDialogTooltips(HWND hDlg);

#define WM_RENDER_COVER (WM_USER + 100)
// формат: "Global\\{GUID}")
#define SINGLE_INSTANCE_MUTEX_NAME L"Global\\IRPffmpegInstanceMutex_1"

static RadioPlaylist* FindRadioPlaylist(const std::wstring& path)
{
    const auto found = g_stationPlaylists.find(path);
    return found == g_stationPlaylists.end() ? nullptr : &found->second;
}

static const std::vector<PlaylistItem>& ViewedStations()
{
    static const std::vector<PlaylistItem> empty;
    const auto* viewed = FindRadioPlaylist(g_openStationPlaylist);
    return viewed && viewed->loaded ? viewed->stations : empty;
}

static int FindStationRow(const std::vector<PlaylistItem>& stations, const std::wstring& url, int rowHint = -1)
{
    if (url.empty()) return -1;
    if (rowHint >= 0 && rowHint < static_cast<int>(stations.size()) && stations[rowHint].url == url) return rowHint;
    const auto found = std::find_if(stations.begin(), stations.end(), [&](const auto& station) {
        return station.url == url;
    });
    return found == stations.end() ? -1 : static_cast<int>(found - stations.begin());
}

static int ViewedPlayingRow()
{
    return SameLocalPath(g_activeRadio.playlistPath, g_openStationPlaylist)
        ? FindStationRow(ViewedStations(), g_activeRadio.url, g_activeRadio.rowHint) : -1;
}

static PlaylistItem* ActiveStation()
{
    if (g_activeRadio.url.empty()) return nullptr;
    if (auto* active = FindRadioPlaylist(g_activeRadio.playlistPath); active && active->loaded) {
        const int row = FindStationRow(active->stations, g_activeRadio.url, g_activeRadio.rowHint);
        if (row >= 0) return &active->stations[row];
    }
    return &g_activeRadioFallback;
}

static void SaveAppSettings()
{
    StationPlaylistCatalog catalog;
    catalog.lastOpened = g_lastStationPlaylist;
    catalog.lastRadioPlaylist = g_activeRadio.playlistPath;
    catalog.lastRadioUrl = g_activeRadio.url;
    for (const auto& path : g_stationPlaylistPaths) {
        const auto& entry = g_stationPlaylists.at(path);
        catalog.entries.push_back({ path, entry.selectedUrl, entry.stations });
    }
    static const std::vector<PlaylistItem> empty;
    const auto* legacy = FindRadioPlaylist(kDefaultStationPlaylist);
    const auto& stations = legacy ? legacy->stations : empty;

    MainBrowseState view;
    const int tab = TabCtrl_GetCurSel(GetDlgItem(g_hMainWnd, IDC_MAIN_LIST_TABS));
    if (tab >= 0 && tab <= static_cast<int>(MainListTab::Folders)) view.tab = static_cast<MainListTab>(tab);
    view.stationPlaylist = g_openStationPlaylist;
    if (g_localFolderRestore == LocalFolderRestore::Pending) {
        view.localFolder = g_restoreLocalFolder;
        view.localTrack = g_restoreLocalTrack;
    }
    else if (!g_openLocalFolder.empty()) {
        view.localFolder = g_openLocalFolder;
        const int row = ListView_GetNextItem(GetDlgItem(g_hMainWnd, IDC_FOLDER_LIST), -1, LVNI_SELECTED);
        if (row >= 0 && static_cast<size_t>(row) < g_localRows.size() && !g_localRows[row].isFolder) {
            view.localTrack = g_localRows[row].path;
        }
        else if (g_localFolderLoading) view.localTrack = g_localPathToSelect;
        else if (g_localMode && !g_localQueue->removed && SameLocalPath(view.localFolder, g_localQueue->folder)) {
            if (const auto* path = g_localQueue->Current()) view.localTrack = *path;
        }
    }
    savePlaylistToDat(L"app.dat", stations, legacy ? FindStationRow(stations, legacy->selectedUrl) : -1, catalog, view);
}

static std::wstring NormalizeStationPlaylistPath(const std::wstring& path)
{
    if (path == kDefaultStationPlaylist) return path;
    if (path.empty() || path.size() > kLocalMaxPathChars || path.find(L'\0') != std::wstring::npos) return {};
    const auto file = std::filesystem::path(path).lexically_normal().make_preferred();
    if (!file.is_absolute() || !SameLocalPath(file.extension().native(), L".m3u")) return {};
    std::error_code ec;
    const auto legacy = std::filesystem::absolute(kDefaultStationPlaylist, ec).lexically_normal().make_preferred();
    return !ec && SameLocalPath(file.native(), legacy.native()) ? kDefaultStationPlaylist : file.native();
}

static bool ReadPlaylistVersion(const std::wstring& path, BY_HANDLE_FILE_INFORMATION& version)
{
    const HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool ok = GetFileInformationByHandle(file, &version) &&
        !(version.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    CloseHandle(file);
    return ok;
}

static bool SamePlaylistVersion(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b)
{
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow &&
        a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
        CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
}

static bool SavePlaylistToM3U(const std::wstring& filename, const std::vector<PlaylistItem>& items)
{
    auto* entry = FindRadioPlaylist(filename);
    if (!entry || !entry->loaded || entry->loading || !entry->text.editable) return false;
    const auto unchanged = [&] {
        BY_HANDLE_FILE_INFORMATION current{};
        return ReadPlaylistVersion(filename, current) && SamePlaylistVersion(entry->version, current);
    };
    if (!unchanged()) return false;
    const auto bytes = SerializeStationPlaylist(items, entry->text);
    if (bytes.empty() || bytes.size() > MAXDWORD) return false;
    const auto temp = filename + L".irp." + std::to_wstring(GetCurrentProcessId()) + L"." +
        std::to_wstring(GetTickCount64()) + L".tmp";
    const HANDLE output = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool complete = WriteFile(output, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        written == bytes.size() && FlushFileBuffers(output);
    const bool closed = CloseHandle(output) != FALSE;
    BY_HANDLE_FILE_INFORMATION staged{};
    if (complete && closed && ReadPlaylistVersion(temp, staged) && unchanged() &&
        MoveFileExW(temp.c_str(), filename.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        entry->version = staged;
        return true;
    }
    DeleteFileW(temp.c_str());
    return false;
}
// -------------------------------
// Callbacks and Helpers
// -------------------------------

// FFmpeg interrupt callback
static int interrupt_callback(void* ctx) {
    std::atomic_bool* q = static_cast<std::atomic_bool*>(ctx);
    return q->load();
}

// Logging function
std::mutex log_mutex;
void LogToUI(const std::string& message) {
	// Log to debug log file if enabled
    if (!g_enableDebugLogFile.load()) {
        return;
    }

    std::lock_guard<std::mutex> lock(log_mutex);
    std::ofstream log_file("debug_log.txt", std::ios_base::app);
    if (log_file.is_open()) {
        auto now = std::chrono::system_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm;
        localtime_s(&tm, &t);

        std::stringstream ss;
        ss << "[" << std::this_thread::get_id() << "] "
            << std::put_time(&tm, "%H:%M:%S") << '.' << std::setfill('0') << std::setw(3) << ms.count()
            << ": " << message << std::endl;

        log_file << ss.str();
        // Also write to debug output, as it's still useful if not deadlocking
        //OutputDebugStringA(ss.str().c_str());
    }
}

void PostFfmpegStatus(const std::wstring& status)
{
    if (!g_hMainWnd) return;

    auto* text = new std::wstring(status);
    if (!PostMessageW(g_hMainWnd, WM_APP_FFMPEG_STATUS, 0, (LPARAM)text)) {
        delete text;
    }
}

static void RefreshCoverTrackLabels(HWND hDlg, bool redraw);

static void InvalidateNowPlayingBar(HWND hDlg, bool redrawCover = true)
{
    HWND hBar = GetDlgItem(hDlg, IDC_STATIC_NOW_PLAYING_BAR);
    if (hBar) {
        InvalidateRect(hBar, NULL, FALSE);
    }
    RefreshCoverTrackLabels(hDlg, redrawCover);
    CompactModeInvalidateTitle();
}

static void UpdatePlayPauseButtonIcon(HWND hDlg)
{
    HWND hButton = GetDlgItem(hDlg, IDC_BUTTON_PP);
    if (hButton) {
        InvalidateRect(hButton, nullptr, FALSE);
    }
}

static void ForceForegroundWindow(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) {
        return;
    }

    if (IsIconic(hWnd)) {
        ShowWindow(hWnd, SW_RESTORE);
    }
    else {
        ShowWindow(hWnd, SW_SHOWNORMAL);
    }

    HWND hForeground = GetForegroundWindow();
    DWORD foregroundThreadId = GetWindowThreadProcessId(hForeground, nullptr);
    DWORD currentThreadId = GetCurrentThreadId();

    bool attached = false;
    if (foregroundThreadId != 0 && foregroundThreadId != currentThreadId) {
        attached = AttachThreadInput(foregroundThreadId, currentThreadId, TRUE) != FALSE;
    }

    BringWindowToTop(hWnd);
    SetActiveWindow(hWnd);
    SetForegroundWindow(hWnd);
    SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    if (attached) {
        AttachThreadInput(foregroundThreadId, currentThreadId, FALSE);
    }
}

static bool ShouldEnsureForeground(HWND hWnd)
{
    return hWnd &&
        IsWindow(hWnd) &&
        !g_isInTray &&
        !g_isReallyExiting &&
        !g_restoringFromTray &&
        !g_minimizeToTrayFromCaptionButton &&
        !IsIconic(hWnd) &&
        IsWindowVisible(hWnd);
}

static std::wstring GetPlaylistDisplayName(const PlaylistItem& station)
{
    if (g_enableIcyStationNameUpdates &&
        !station.disable_name_icy && !station.name_icy.empty()) {
        return station.name_icy;
    }
    return station.name;
}

static std::wstring GetRecordingStationName(const PlaylistItem& station)
{
    auto name = GetPlaylistDisplayName(station);
    return name == station.url ? std::wstring{} : name;
}

static std::wstring GetNowPlayingTitleText()
{
    if (g_localMode) {
        if (g_localNowPlaying.artist.empty()) return g_localNowPlaying.title;
        return g_localNowPlaying.artist + L" - " + g_localNowPlaying.title;
    }
    if (!g_nowPlayingTitle.empty()) {
        return g_nowPlayingTitle;
    }

    if (const auto* station = ActiveStation()) return GetPlaylistDisplayName(*station);

    return Tr("nowplaying.no_data", L"Нет данных о треке");
}

static void CleanupTrackToastSdl()
{
    if (g_trackToastRenderer) {
        SDL_DestroyRenderer(g_trackToastRenderer);
        g_trackToastRenderer = nullptr;
    }
    if (g_trackToastSdlWindow) {
        SDL_DestroyWindow(g_trackToastSdlWindow);
        g_trackToastSdlWindow = nullptr;
    }
}

static void ConfigureTrackToastLayeredWindow(HWND hWnd)
{
    if (!hWnd) {
        return;
    }

    LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_LAYERED) == 0) {
        SetWindowLongPtrW(hWnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
    }

    SetLayeredWindowAttributes(hWnd, 0, kTrackToastLayeredAlpha, LWA_ALPHA);

    g_trackToastUsesDwmBorder = false;
    BOOL compositionEnabled = FALSE;
    if (SUCCEEDED(DwmIsCompositionEnabled(&compositionEnabled)) && compositionEnabled) {
        const int cornerPreference = kDwmCornerRound;
        const HRESULT cornerResult = DwmSetWindowAttribute(
            hWnd,
            kDwmWindowCornerPreferenceAttribute,
            &cornerPreference,
            sizeof(cornerPreference));

        const COLORREF borderColor = RGB(190, 190, 190);
        const HRESULT borderResult = DwmSetWindowAttribute(
            hWnd,
            kDwmBorderColorAttribute,
            &borderColor,
            sizeof(borderColor));

        g_trackToastUsesDwmBorder = SUCCEEDED(cornerResult) && SUCCEEDED(borderResult);
    }
}

static void RestartTrackToastHideTimer(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) {
        return;
    }

    KillTimer(hWnd, IDT_TRACK_TOAST_HIDE);
    SetTimer(hWnd, IDT_TRACK_TOAST_HIDE, kTrackToastHideDelayMs, nullptr);
}

static void SaveTrackToastPosition(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd)) {
        return;
    }

    RECT toastRc = {};
    if (GetWindowRect(hWnd, &toastRc)) {
        g_trackToastPositionSaved = true;
        g_trackToastX = toastRc.left;
        g_trackToastY = toastRc.top;
    }
}

static void FinishTrackToastDrag(HWND hWnd, bool releaseCapture)
{
    if (!g_trackToastDragging) {
        return;
    }

    g_trackToastDragging = false;
    if (releaseCapture && GetCapture() == hWnd) {
        ReleaseCapture();
    }

    SaveTrackToastPosition(hWnd);
    RestartTrackToastHideTimer(hWnd);
}

static bool EnsureTrackToastSdl(HWND hWnd)
{
    if (g_trackToastRenderer) {
        return true;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "2");
    g_trackToastSdlWindow = SDL_CreateWindowFrom(hWnd);
    if (!g_trackToastSdlWindow) {
        return false;
    }

    g_trackToastRenderer = SDL_CreateRenderer(g_trackToastSdlWindow, -1, SDL_RENDERER_SOFTWARE);
    if (!g_trackToastRenderer) {
        g_trackToastRenderer = SDL_CreateRenderer(g_trackToastSdlWindow, -1, SDL_RENDERER_ACCELERATED);
    }

    if (!g_trackToastRenderer) {
        CleanupTrackToastSdl();
        return false;
    }

    SDL_SetRenderDrawBlendMode(g_trackToastRenderer, SDL_BLENDMODE_BLEND);
    return true;
}

static constexpr int kTrackToastTextPaddingX = 12;
static constexpr int kTrackToastTextPaddingY = 4;
static constexpr int kTrackToastMaxTextLines = 3;

static std::wstring NormalizeTrackToastTitleText(const std::wstring& text)
{
    std::wstring normalized;
    normalized.reserve(text.size());

    bool previousWasSpace = false;
    for (wchar_t ch : text) {
        if (std::iswspace(ch)) {
            if (!previousWasSpace) {
                normalized.push_back(L' ');
                previousWasSpace = true;
            }
        }
        else {
            normalized.push_back(ch);
            previousWasSpace = false;
        }
    }

    while (!normalized.empty() && normalized.front() == L' ') {
        normalized.erase(normalized.begin());
    }
    while (!normalized.empty() && normalized.back() == L' ') {
        normalized.pop_back();
    }

    return normalized;
}

static int MeasureTrackToastTextWidth(HDC hdc, const std::wstring& text)
{
    SIZE size = {};
    if (text.empty()) {
        return 0;
    }
    GetTextExtentPoint32W(hdc, text.c_str(), static_cast<int>(text.size()), &size);
    return size.cx;
}

static std::wstring EllipsizeTrackToastLine(HDC hdc, const std::wstring& text, int maxWidth)
{
    static const std::wstring ellipsis = L"...";
    if (MeasureTrackToastTextWidth(hdc, text) <= maxWidth) {
        return text;
    }
    if (MeasureTrackToastTextWidth(hdc, ellipsis) > maxWidth) {
        return std::wstring();
    }

    std::wstring result = text;
    while (!result.empty()) {
        result.pop_back();
        while (!result.empty() && result.back() == L' ') {
            result.pop_back();
        }

        std::wstring candidate = result + ellipsis;
        if (MeasureTrackToastTextWidth(hdc, candidate) <= maxWidth) {
            return candidate;
        }
    }

    return ellipsis;
}

static std::vector<std::wstring> BuildTrackToastTextLines(HDC hdc, int width)
{
    const int maxTextWidth = (std::max)(1, width - kTrackToastTextPaddingX * 2);
    const std::wstring text = NormalizeTrackToastTitleText(g_trackToastTitle);

    std::vector<std::wstring> words;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t next = text.find(L' ', pos);
        if (next == std::wstring::npos) {
            words.push_back(text.substr(pos));
            break;
        }
        if (next > pos) {
            words.push_back(text.substr(pos, next - pos));
        }
        pos = next + 1;
    }

    std::vector<std::wstring> lines;
    std::wstring current;
    size_t wordIndex = 0;

    while (wordIndex < words.size() && lines.size() < kTrackToastMaxTextLines) {
        const std::wstring& word = words[wordIndex];
        std::wstring candidate = current.empty() ? word : current + L" " + word;

        if (MeasureTrackToastTextWidth(hdc, candidate) <= maxTextWidth) {
            current = std::move(candidate);
            ++wordIndex;
            continue;
        }

        if (current.empty()) {
            lines.push_back(EllipsizeTrackToastLine(hdc, word, maxTextWidth));
            ++wordIndex;
        }
        else {
            lines.push_back(current);
            current.clear();
        }
    }

    if (!current.empty() && lines.size() < kTrackToastMaxTextLines) {
        lines.push_back(current);
    }

    if (wordIndex < words.size() && !lines.empty()) {
        std::wstring tail = lines.back();
        for (size_t i = wordIndex; i < words.size(); ++i) {
            if (!tail.empty()) {
                tail += L" ";
            }
            tail += words[i];
        }
        lines.back() = EllipsizeTrackToastLine(hdc, tail, maxTextWidth);
    }

    if (lines.empty()) {
        lines.push_back(L"");
    }

    return lines;
}

static int GetTrackToastLineHeight(HDC hdc)
{
    TEXTMETRICW tm = {};
    if (GetTextMetricsW(hdc, &tm)) {
        return tm.tmHeight + tm.tmExternalLeading;
    }
    return 18;
}

static int CalculateTrackToastOverlayHeight(HDC hdc, int width, HFONT hFont)
{
    HFONT hOldFont = hFont ? (HFONT)SelectObject(hdc, hFont) : nullptr;

    const int lineHeight = GetTrackToastLineHeight(hdc);
    const auto lines = BuildTrackToastTextLines(hdc, width);
    const int textHeight = lineHeight * static_cast<int>(lines.size());

    if (hOldFont) {
        SelectObject(hdc, hOldFont);
    }

    return (std::max)(lineHeight + kTrackToastTextPaddingY * 2, textHeight + kTrackToastTextPaddingY * 2);
}

static HFONT CreateTrackToastTitleFont()
{
    LOGFONTW lf = {};
    lf.lfHeight = -15;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, L"Segoe UI");

    return CreateFontIndirectW(&lf);
}

static void LayoutTrackToastText(HWND hWnd)
{
    if (!g_hTrackToastText) {
        return;
    }

    RECT rc = {};
    GetClientRect(hWnd, &rc);
    int overlayHeight = 22;
    HDC overlayDc = GetDC(hWnd);
    if (overlayDc) {
        HFONT hTitleFont = CreateTrackToastTitleFont();
        overlayHeight = CalculateTrackToastOverlayHeight(overlayDc, rc.right - rc.left, hTitleFont);
        if (hTitleFont) {
            DeleteObject(hTitleFont);
        }
        ReleaseDC(hWnd, overlayDc);
    }
    SetWindowPos(g_hTrackToastText, HWND_TOP, 0, 0, rc.right - rc.left, overlayHeight,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_hTrackToastText, nullptr, TRUE);
}

static void DrawTrackToastText(HWND hWnd, HDC hdc)
{
    RECT rc = {};
    GetClientRect(hWnd, &rc);

    HFONT hTitleFont = CreateTrackToastTitleFont();
    HFONT hOldFont = hTitleFont ? (HFONT)SelectObject(hdc, hTitleFont) : nullptr;

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(245, 245, 245));

    const auto lines = BuildTrackToastTextLines(hdc, rc.right - rc.left);
    const int lineHeight = GetTrackToastLineHeight(hdc);
    int y = kTrackToastTextPaddingY;

    for (const std::wstring& line : lines) {
        RECT textRect = {
            kTrackToastTextPaddingX,
            y,
            rc.right - kTrackToastTextPaddingX,
            y + lineHeight
        };
        DrawTextW(hdc, line.c_str(), -1, &textRect,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        y += lineHeight;
    }

    if (hOldFont) {
        SelectObject(hdc, hOldFont);
    }
    if (hTitleFont) {
        DeleteObject(hTitleFont);
    }
}

static void DrawTrackToast(HWND hWnd, HDC hdc)
{
    RECT rc = {};
    GetClientRect(hWnd, &rc);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    int overlayHeight = 22;
    HDC overlayDc = GetDC(hWnd);
    if (overlayDc) {
        HFONT hTitleFont = CreateTrackToastTitleFont();
        overlayHeight = CalculateTrackToastOverlayHeight(overlayDc, width, hTitleFont);
        if (hTitleFont) {
            DeleteObject(hTitleFont);
        }
        ReleaseDC(hWnd, overlayDc);
    }

    if (EnsureTrackToastSdl(hWnd)) {
        SDL_SetRenderDrawColor(g_trackToastRenderer, 35, 38, 44, 255);
        SDL_RenderClear(g_trackToastRenderer);

        SDL_Surface* loadedSurface = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_coverFileMutex);
            loadedSurface = IMG_Load("cover_cache\\cover.jpg");
        }

        if (loadedSurface) {
            SDL_Texture* coverTexture = SDL_CreateTextureFromSurface(g_trackToastRenderer, loadedSurface);
            SDL_FreeSurface(loadedSurface);

            if (coverTexture) {
                SDL_Rect dst = { 0, 0, width, height };
                SDL_RenderCopy(g_trackToastRenderer, coverTexture, nullptr, &dst);
                SDL_DestroyTexture(coverTexture);
            }
        }

        SDL_SetRenderDrawBlendMode(g_trackToastRenderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(g_trackToastRenderer, 0, 0, 0, 190);
        SDL_Rect overlayRect = { 0, 0, width, overlayHeight };
        SDL_RenderFillRect(g_trackToastRenderer, &overlayRect);

        if (!g_trackToastUsesDwmBorder) {
            SDL_SetRenderDrawBlendMode(g_trackToastRenderer, SDL_BLENDMODE_NONE);
            SDL_SetRenderDrawColor(g_trackToastRenderer, 190, 190, 190, 255);
            SDL_Rect borderRect = { 0, 0, width - 1, height - 1 };
            SDL_RenderDrawRect(g_trackToastRenderer, &borderRect);
        }

        SDL_RenderPresent(g_trackToastRenderer);
    }
    else {
        HBRUSH fallbackBrush = CreateSolidBrush(RGB(35, 38, 44));
        FillRect(hdc, &rc, fallbackBrush);
        DeleteObject(fallbackBrush);

        RECT overlayRect = { 0, 0, width, overlayHeight };
        HBRUSH overlayBrush = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(hdc, &overlayRect, overlayBrush);
        DeleteObject(overlayBrush);

        if (!g_trackToastUsesDwmBorder) {
            HBRUSH borderBrush = CreateSolidBrush(RGB(190, 190, 190));
            FrameRect(hdc, &rc, borderBrush);
            DeleteObject(borderBrush);
        }
    }

    LayoutTrackToastText(hWnd);
}

static LRESULT CALLBACK TrackToastTextProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        DrawTrackToastText(hWnd, hdc);
        EndPaint(hWnd, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
    {
        HWND hParent = GetParent(hWnd);
        if (hParent) {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            MapWindowPoints(hWnd, hParent, &pt, 1);
            SendMessageW(hParent, msg, wParam, MAKELPARAM(pt.x, pt.y));
            return 0;
        }
        break;
    }
    case WM_NCDESTROY:
        if (g_hTrackToastText == hWnd) {
            g_hTrackToastText = nullptr;
        }
        break;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static LRESULT CALLBACK TrackToastProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        DrawTrackToast(hWnd, hdc);
        EndPaint(hWnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wParam == IDT_TRACK_TOAST_HIDE) {
            KillTimer(hWnd, IDT_TRACK_TOAST_HIDE);
            ShowWindow(hWnd, SW_HIDE);
            return 0;
        }
        break;
    case WM_LBUTTONDOWN:
        KillTimer(hWnd, IDT_TRACK_TOAST_HIDE);
        g_trackToastDragging = true;
        g_trackToastDragOffset.x = GET_X_LPARAM(lParam);
        g_trackToastDragOffset.y = GET_Y_LPARAM(lParam);
        SetCapture(hWnd);
        return 0;
    case WM_MOUSEMOVE:
        if (g_trackToastDragging) {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hWnd, &pt);
            int x = pt.x - g_trackToastDragOffset.x;
            int y = pt.y - g_trackToastDragOffset.y;
            SetWindowPos(hWnd, HWND_TOPMOST, x, y, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            return 0;
        }
        break;
    case WM_LBUTTONUP:
        if (g_trackToastDragging) {
            FinishTrackToastDrag(hWnd, true);
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        FinishTrackToastDrag(hWnd, false);
        break;
    case WM_NCDESTROY:
        CleanupTrackToastSdl();
        if (g_hTrackToastText && GetParent(g_hTrackToastText) == hWnd) {
            g_hTrackToastText = nullptr;
        }
        if (g_hTrackToast == hWnd) {
            g_hTrackToast = nullptr;
        }
        break;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void RegisterTrackToastClass()
{
    static bool registered = false;
    static bool textRegistered = false;
    if (registered && textRegistered) {
        return;
    }

    HINSTANCE hInstance = GetModuleHandleW(nullptr);
    HCURSOR hCursor = LoadCursor(nullptr, IDC_ARROW);

    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = TrackToastProc;
        wc.hInstance = hInstance;
        wc.hCursor = hCursor;
        wc.hbrBackground = nullptr;
        wc.lpszClassName = TRACK_TOAST_CLASS;

        if (RegisterClassW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            registered = true;
        }
    }

    if (!textRegistered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = TrackToastTextProc;
        wc.hInstance = hInstance;
        wc.hCursor = hCursor;
        wc.hbrBackground = nullptr;
        wc.lpszClassName = TRACK_TOAST_TEXT_CLASS;

        if (RegisterClassW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            textRegistered = true;
        }
    }

}

static void ShowTrackToastIfNeeded(HWND hOwner)
{
    const bool showInCurrentMode = g_isInTray || (CompactModeIsActive() && !g_isInTray);
    if (!g_showTrackToast || !showInCurrentMode) {
        return;
    }

    g_trackToastTitle = GetNowPlayingTitleText();
    if (g_trackToastTitle.empty() || g_trackToastTitle == Tr("nowplaying.no_data", L"Нет данных о треке")) {
        return;
    }

    RegisterTrackToastClass();

    if (!g_hTrackToast) {
        g_hTrackToast = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
            TRACK_TOAST_CLASS,
            L"",
            WS_POPUP,
            CW_USEDEFAULT, CW_USEDEFAULT,
            kTrackToastSize, kTrackToastSize,
            hOwner,
            nullptr,
            GetModuleHandleW(nullptr),
            nullptr);
    }

    if (!g_hTrackToast) {
        return;
    }
    ConfigureTrackToastLayeredWindow(g_hTrackToast);

    if (!g_hTrackToastText) {
        g_hTrackToastText = CreateWindowExW(
            WS_EX_TRANSPARENT,
            TRACK_TOAST_TEXT_CLASS,
            L"",
            WS_CHILD | WS_VISIBLE,
            0, 0,
            kTrackToastSize, 24,
            g_hTrackToast,
            nullptr,
            GetModuleHandleW(nullptr),
            nullptr);
    }

    CleanupTrackToastSdl();

    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    HMONITOR hMon = MonitorFromWindow(hOwner, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(hMon, &mi)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &mi.rcWork, 0);
    }

    int x = mi.rcWork.right - kTrackToastSize - kTrackToastMargin;
    int y = mi.rcWork.bottom - kTrackToastSize - kTrackToastMargin;
    if (g_trackToastPositionSaved) {
        x = g_trackToastX;
        y = g_trackToastY;
    }

    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;
    if (x + kTrackToastSize > mi.rcWork.right) x = mi.rcWork.right - kTrackToastSize;
    if (y + kTrackToastSize > mi.rcWork.bottom) y = mi.rcWork.bottom - kTrackToastSize;

    SetWindowPos(g_hTrackToast, HWND_TOPMOST, x, y, kTrackToastSize, kTrackToastSize,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    LayoutTrackToastText(g_hTrackToast);
    InvalidateRect(g_hTrackToast, nullptr, TRUE);
    UpdateWindow(g_hTrackToast);
    if (g_hTrackToastText) {
        InvalidateRect(g_hTrackToastText, nullptr, TRUE);
        UpdateWindow(g_hTrackToastText);
    }
    RestartTrackToastHideTimer(g_hTrackToast);
}

static bool IsTransientPlaybackStatus(const std::wstring& status)
{
    if (status.empty() || status == TrString("status.stopped", L"Остановлено")) {
        return false;
    }

    if (status.rfind(L"\u25B7", 0) == 0) {
        return false;
    }

    static const wchar_t* tokens[] = {
        L"FFmpeg",
        L"Подключение",
        L"Чтение",
        L"Анализ",
        L"Используемый",
        L"Ошибка",
        L"Поток",
        L"таймаут",
        L"Переподключение",
        L"Попытка",
        L"Аудиоустройство",
        L"Пропускаем",
        L"Connecting",
        L"Reading",
        L"Analyzing",
        L"Active",
        L"Error",
        L"Failed",
        L"Stream",
        L"timeout",
        L"Reconnecting",
        L"Attempt",
        L"Audio device",
        L"Skipping"
    };

    for (const wchar_t* token : tokens) {
        if (status.find(token) != std::wstring::npos) {
            return true;
        }
    }

    return false;
}

struct NowPlayingBarState {
    std::wstring text;
    bool live = false;
};

static std::wstring FormatPlaybackTime(int seconds)
{
    wchar_t text[24] = {};
    if (seconds >= 3600) swprintf_s(text, L"%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else swprintf_s(text, L"%02d:%02d", seconds / 60, seconds % 60);
    return text;
}

static NowPlayingBarState GetNowPlayingBarState()
{
    if (!g_missingLocalTrackName.empty()) {
        return { TrString("folders.file_missing", L"Файл не найден:") + L" " + g_missingLocalTrackName };
    }
    const bool isRunning = g_localMode ? g_localInProgress : running.load();
    const bool showLufsStatus =
        g_enableLufsGainNormalizer && isRunning && !g_lufsNormalizerStatus.empty();
    if (g_localMode) {
        if (!g_nowPlayingStatus.empty()) return { g_nowPlayingStatus };
        constexpr wchar_t separator[] = L" \u2022 ";
        auto barText = g_localNowPlaying.fileType;
        if (!barText.empty()) barText += separator;
        barText += FormatPlaybackTime(g_localElapsedSeconds);
        if (g_localNowPlaying.durationSeconds > 0) {
            barText += L" / " + FormatPlaybackTime(g_localNowPlaying.durationSeconds);
        }
        if (isRunning && g_localPreGainDb) {
            wchar_t gain[32]{};
            swprintf_s(gain, L"PG %+.1f dB", *g_localPreGainDb);
            barText += separator;
            barText += gain;
        }
        if (showLufsStatus && (!g_localTrackPreGain || kAllowLocalLufsWithPreGain)) {
            barText += separator;
            barText += g_lufsNormalizerStatus;
        }
        return { std::move(barText), false };
    }
    const bool appendBadServerDataStatus =
        g_nowPlayingStatus == TrString("status.skipping_bad_server_data", L"Пропускаем битые данные от сервера...") ||
        g_nowPlayingStatus == L"Пропускаем битые данные от сервера..." ||
        g_nowPlayingStatus == L"Skipping corrupted data from server...";
    const bool streamInfoReady = g_audioStreamInfoAllowed.load() && !g_nowPlayingStreamInfo.empty();
    const bool showStreamInfo = !appendBadServerDataStatus && streamInfoReady;
    const bool showLimiterStatus =
        g_enableLimiterGainRider && isRunning && !g_limiterRiderStatus.empty();

    if (!appendBadServerDataStatus && IsTransientPlaybackStatus(g_nowPlayingStatus)) {
        return { g_nowPlayingStatus };
    }

    std::wstring barText;

    if ((showStreamInfo || appendBadServerDataStatus || showLimiterStatus || showLufsStatus) &&
        isRunning &&
        !g_nowPlayingElapsed.empty()) {
        barText = g_nowPlayingElapsed;
    }

    if (showLimiterStatus) {
        if (!barText.empty()) {
            barText += L"   ";
        }
        barText += g_limiterRiderStatus;
    }

    if (showLufsStatus) {
        if (!barText.empty()) {
            barText += L"   ";
        }
        barText += g_lufsNormalizerStatus;
    }

    if (appendBadServerDataStatus) {
        if (!barText.empty()) {
            barText += L"   ";
        }
        barText += g_nowPlayingStatus;
    }

    if (showStreamInfo) {
        if (!barText.empty()) {
            barText += L"   ";
        }
        barText += g_nowPlayingStreamInfo;
    }

    if (barText.empty()) {
        barText = g_nowPlayingStatus.empty() ? TrString("status.stopped", L"Остановлено") : g_nowPlayingStatus;
    }

    return { std::move(barText), isRunning && streamInfoReady };
}

static std::wstring GetCompactModeTitleText()
{
    return GetNowPlayingTitleText();
}

static std::wstring GetCompactModeElapsedText()
{
    return g_localMode ? FormatPlaybackTime(g_localElapsedSeconds) : g_nowPlayingElapsed;
}

static bool IsCompactModePlaybackRunning()
{
    return g_localMode ? g_localInProgress : running.load();
}

static void RefreshCompactModeTooltips(HWND hDlg)
{
    SetupMainDialogTooltips(hDlg);
}

static void LayoutFluentMainWindow(HWND hDlg);
static void ShowSelectedMainList(HWND hDlg);

static void InvalidateCompactModeNormalText(HWND hDlg)
{
    LayoutFluentMainWindow(hDlg);
    ShowSelectedMainList(hDlg);
    InvalidateNowPlayingBar(hDlg);
}

static void RememberCompactModePosition(int x, int y)
{
    g_compactModePositionSaved = true;
    g_compactModeX = x;
    g_compactModeY = y;
}

static std::string TrimAsciiCopy(std::string value)
{
    auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };

    value.erase(value.begin(),
        std::find_if(value.begin(), value.end(), notSpace));
    value.erase(
        std::find_if(value.rbegin(), value.rend(), notSpace).base(),
        value.end());

    return value;
}

static std::string ToLowerAsciiCopy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

static bool IsInterestingFfmpegStatusLine(const std::string& lower)
{
    return lower.find("http") != std::string::npos ||
           lower.find("icy") != std::string::npos ||
           lower.find("metadata") != std::string::npos ||
           lower.find("reconnect") != std::string::npos ||
           lower.find("retry") != std::string::npos ||
           lower.find("timeout") != std::string::npos ||
           lower.find("timed out") != std::string::npos ||
           lower.find("error") != std::string::npos ||
           lower.find("failed") != std::string::npos ||
           lower.find("disconnect") != std::string::npos ||
           lower.find("network") != std::string::npos;
}

static bool IsNoisyFfmpegAdvisoryLine(const std::string& lower)
{
    return lower.find("if you want to help") != std::string::npos ||
           lower.find("upload a sample") != std::string::npos ||
           lower.find("sample of this file") != std::string::npos ||
           lower.find("ffmpeg-devel") != std::string::npos ||
           lower.find("ffmpeg.org/bugreports") != std::string::npos ||
           lower.find("is not implemented") != std::string::npos ||
           lower.find("update your ffmpeg version") != std::string::npos;
}

static bool IsNoisyFfmpegDecoderLine(const std::string& lower)
{
    return lower.find("header missing") != std::string::npos ||
           lower.find("big_values too big") != std::string::npos ||
           lower.find("error while decoding mpeg audio frame") != std::string::npos ||
           lower.find("invalid new backstep") != std::string::npos ||
           lower.find("invalid block type") != std::string::npos ||
           lower.find("switch point in") != std::string::npos;
}

static const char* FfmpegLogLevelName(int level)
{
    if (level <= AV_LOG_PANIC) return "panic";
    if (level <= AV_LOG_FATAL) return "fatal";
    if (level <= AV_LOG_ERROR) return "error";
    if (level <= AV_LOG_WARNING) return "warning";
    if (level <= AV_LOG_INFO) return "info";
    return "debug";
}

static HWND CreateTooltipWindow(HWND hParent)
{
    static const wchar_t kTooltipProp[] = L"IRPFFmpegTooltipWindow";
    if (HWND hOldTooltip = reinterpret_cast<HWND>(GetPropW(hParent, kTooltipProp))) {
        DestroyWindow(hOldTooltip);
        RemovePropW(hParent, kTooltipProp);
    }

    HWND hTooltip = CreateWindowExW(
        WS_EX_TOPMOST,
        TOOLTIPS_CLASSW,
        nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT,
        hParent,
        nullptr,
        GetModuleHandleW(nullptr),
        nullptr);

    if (hTooltip) {
        SetWindowPos(hTooltip, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SendMessageW(hTooltip, TTM_SETMAXTIPWIDTH, 0, 360);
        SendMessageW(hTooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 450);
        SendMessageW(hTooltip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 8000);
        SetPropW(hParent, kTooltipProp, reinterpret_cast<HANDLE>(hTooltip));
    }

    return hTooltip;
}

static void AddTooltip(HWND hTooltip, HWND hParent, HWND hControl, const wchar_t* text)
{
    if (!hTooltip || !hParent || !hControl || !text || !*text) {
        return;
    }

    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = hParent;
    ti.uId = reinterpret_cast<UINT_PTR>(hControl);
    ti.lpszText = const_cast<LPWSTR>(text);

    SendMessageW(hTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
}

static void PopulateLanguageCombo(HWND hDlg)
{
    HWND hCombo = GetDlgItem(hDlg, IDC_COMBO_LANGUAGE);
    if (!hCombo) {
        return;
    }

    LoadAvailableLanguages();
    const auto& languageOptions = GetAvailableLanguages();
    SendMessageW(hCombo, CB_RESETCONTENT, 0, 0);

    int selectedIndex = 0;
    for (size_t i = 0; i < languageOptions.size(); ++i) {
        int idx = static_cast<int>(SendMessageW(hCombo, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(languageOptions[i].displayName.c_str())));
        SendMessageW(hCombo, CB_SETITEMDATA, idx, static_cast<LPARAM>(i));
        if (languageOptions[i].id == g_languageId) {
            selectedIndex = idx;
        }
    }

    if (!languageOptions.empty()) {
        SendMessageW(hCombo, CB_SETCURSEL, selectedIndex, 0);
    }
}

static void ApplySettingsDialogLanguage(HWND hDlg)
{
    SetWindowTextW(hDlg, Tr("settings.title", L"Настройки"));
    SetDlgItemTextW(hDlg, IDC_SETTINGWND_TITLE, Tr("settings.title", L"Настройки"));
    SetDlgItemTextW(hDlg, IDOK, Tr("settings.ok", L"OK"));
    SetDlgItemTextW(hDlg, IDC_GROUP_RECORDING, Tr("settings.group.recording", L" Режимы записи "));
    SetDlgItemTextW(hDlg, IDC_GROUP_EFFECTS, Tr("settings.group.effects", L" Эффекты воспроизведения "));
    SetDlgItemTextW(hDlg, IDC_GROUP_PROGRAM, Tr("settings.group.program", L" Настройки программы "));
    SetDlgItemTextW(hDlg, IDC_STATIC_LANGUAGE, Tr("settings.language", L"Язык:"));
    SetDlgItemTextW(hDlg, IDC_CHECK_MP3, Tr("settings.recording.mp3", L" MP3, LAME, 320 kbit/sec"));
    SetDlgItemTextW(hDlg, IDC_CHECK_FLAC, Tr("settings.recording.flac", L" FLAC, s16, ~1000 kbit/sec"));
    SetDlgItemTextW(hDlg, IDC_CHECK_STEREO_WIDTH, Tr("settings.effect.stereo_width", L" Расширение Стерео"));
    SetDlgItemTextW(hDlg, IDC_CHECK_EXCITER, Tr("settings.effect.exciter", L" Exciter / Яркость"));
    SetDlgItemTextW(hDlg, IDC_CHECK_DEEP_BASS, Tr("settings.effect.deep_bass", L" DeepBass / Глубокий Бас"));
    SetDlgItemTextW(hDlg, IDC_CHECK_SPEECH_INTELLIGIBILITY_COMPRESSOR, Tr("settings.effect.speech_intelligibility_compressor", L" Компрессор разборчивости речи"));
    SetDlgItemTextW(hDlg, IDC_CHECK_LUFS_GAIN_NORMALIZER, Tr("settings.effect.lufs_gain_normalizer", L" LUFS-нормализация станций"));
    SetDlgItemTextW(hDlg, IDC_CHECK_LOCAL_PREGAIN, Tr("settings.effect.local_pregain", L" Предвыравнивание громкости файлов"));
    SetDlgItemTextW(hDlg, IDC_CHECK_LIMITER_GAIN_RIDER, Tr("settings.effect.gain_rider", L" GainRider / Контроль Пиков"));
    SetDlgItemTextW(hDlg, IDC_CHECK_MINIMIZE_TO_TRAY, Tr("settings.program.minimize_to_tray", L" При минимизации отправлять в трей"));
    SetDlgItemTextW(hDlg, IDC_CHECK_SHOW_TRACK_TOAST, Tr("settings.program.show_track_toast", L" В трее и компактном режиме показывать обложку"));
    SetDlgItemTextW(hDlg, IDC_CHECK_COMPACT_ALWAYS_ON_TOP, Tr("settings.program.compact_always_on_top", L" Компактный режим поверх всех окон"));
    SetDlgItemTextW(hDlg, IDC_CHECK_COMPACT_WITHOUT_SPECTRUM, Tr("settings.program.compact_without_spectrum", L" Без спектрограммы в компактном режиме"));
    SetDlgItemTextW(hDlg, IDC_STATIC_SPECTRUM_STYLE, Tr("settings.spectrum.style", L"Вид спектра:"));
    if (HWND combo = GetDlgItem(hDlg, IDC_COMBO_SPECTRUM_STYLE)) {
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        const SpectrumStyle current = GetShowCQTStyle();
        const auto addStyle = [&](SpectrumStyle style, const wchar_t* label) {
            const LRESULT row = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            if (row < 0) return;
            SendMessageW(combo, CB_SETITEMDATA, row, static_cast<LPARAM>(style));
            if (style == current) SendMessageW(combo, CB_SETCURSEL, row, 0);
        };
        addStyle(SpectrumStyle::Segments, Tr("settings.spectrum.segments", L"Сегменты"));
        addStyle(SpectrumStyle::Fire, Tr("settings.spectrum.fire", L"Огонь"));
    }
}

static void ApplyMainDialogLanguage(HWND hDlg)
{
    if (hDlg) {
        SetWindowTextW(hDlg, MAIN_WINDOW_TITLE);
        SetDlgItemTextW(hDlg, IDC_BUTTON_VOLUME, Tr("tooltip.volume", L"Громкость"));
        if (const HWND tabs = GetDlgItem(hDlg, IDC_MAIN_LIST_TABS)) {
            std::wstring labels[] = { TrString("main.stations", L"Радиостанции"),
                TrString("main.history", L"История треков"), TrString("main.folders", L"Папки") };
            for (int i = 0; i < static_cast<int>(_countof(labels)); ++i) {
                auto& label = labels[i];
                CharUpperBuffW(label.data(), static_cast<DWORD>(label.size()));
                TCITEMW item = {};
                item.mask = TCIF_TEXT;
                item.pszText = label.data();
                if (i < TabCtrl_GetItemCount(tabs)) TabCtrl_SetItem(tabs, i, &item);
                else TabCtrl_InsertItem(tabs, i, &item);
            }
            InvalidateRect(tabs, nullptr, FALSE);
        }
        if (g_openLocalFolder.empty()) SetDlgItemTextW(hDlg, IDC_FOLDER_LABEL, Tr("main.folders", L"Папки"));
        if (g_openStationPlaylist.empty()) SetDlgItemTextW(hDlg, IDC_PLAYLIST_LABEL, Tr("playlists.title", L"Плейлисты"));
        InvalidateNowPlayingBar(hDlg);
        InvalidateRect(hDlg, nullptr, FALSE);
        if (g_nowPlayingStatus == L"Остановлено" || g_nowPlayingStatus == L"Stopped") {
            g_nowPlayingStatus = TrString("status.stopped", L"Остановлено");
            InvalidateNowPlayingBar(hDlg);
        }
        SetupMainDialogTooltips(hDlg);
    }
}

static bool IsBrowsingLocalFiles(HWND hDlg)
{
    return !CompactModeIsActive() &&
        TabCtrl_GetCurSel(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS)) == static_cast<int>(MainListTab::Folders);
}

static void SetupMainDialogTooltips(HWND hDlg)
{
    HWND hTooltip = CreateTooltipWindow(hDlg);
    const bool fileControls = g_localMode || (!running.load() && IsBrowsingLocalFiles(hDlg));
    const std::wstring previous = g_localMode ?
        TrString("tooltip.local_return", L"Вернуться к ранее проигранному файлу") :
        TrString("tooltip.previous_station", L"Вернуться к ранее звучавшей станции");
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_PP), fileControls ?
        Tr("tooltip.local_play_stop", L"Воспроизвести или остановить файл") :
        Tr("tooltip.play_stop", L"Воспроизвести или остановить текущую станцию"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_REV), fileControls ?
        Tr("tooltip.local_previous", L"Предыдущий файл") :
        Tr("tooltip.prev_station", L"Перейти к предыдущей станции в списке"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_FORV), fileControls ?
        Tr("tooltip.local_next", L"Следующий файл") :
        Tr("tooltip.next_station", L"Перейти к следующей станции в списке"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_PREVIOUS_STATION), previous.c_str());
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_REC), Tr("tooltip.record", L"Начать или остановить запись текущего потока"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_VOLUME),
        Tr("tooltip.volume", L"Громкость"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_EQ), Tr("tooltip.equalizer", L"Открыть шестиполосный параметрический эквалайзер"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_ST_SETTING), Tr("tooltip.settings", L"Открыть настройки программы"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_COMPACT_PREVIOUS), previous.c_str());
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_BUTTON_COMPACT_RESTORE), Tr("tooltip.compact.restore", L"Вернуться в обычный режим"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_FOLDER_ADD), Tr("folders.add", L"Добавить папку"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_FOLDER_BACK), Tr("folders.back", L"На уровень вверх"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_FOLDER_REFRESH), Tr("folders.refresh", L"Обновить содержимое папки"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_PLAYLIST_ADD), Tr("playlists.add", L"Добавить плейлист"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_PLAYLIST_BACK), Tr("playlists.back", L"К списку плейлистов"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_PLAYLIST_REFRESH), Tr("playlists.refresh", L"Обновить плейлист"));
}

static void SetupSettingsDialogTooltips(HWND hDlg)
{
    HWND hTooltip = CreateTooltipWindow(hDlg);
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_MP3), Tr("tooltip.recording.mp3", L"Записывать поток в MP3 320 kbit/sec"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_FLAC), Tr("tooltip.recording.flac", L"Записывать поток в FLAC без потерь"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_STEREO_WIDTH), Tr("tooltip.effect.stereo_width", L"Включить расширение стереобазы"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_EXCITER), Tr("tooltip.effect.exciter", L"Добавить яркость и выразительность верхним частотам"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_DEEP_BASS), Tr("tooltip.effect.deep_bass", L"Усилить глубину низких частот"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_SPEECH_INTELLIGIBILITY_COMPRESSOR), Tr("tooltip.effect.speech_intelligibility_compressor", L"Поднимать тихие фразы и мягко сжимать громкие для лучшей разборчивости речи"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_LUFS_GAIN_NORMALIZER), Tr("tooltip.effect.lufs_gain_normalizer", L"Медленно приводить уровень разных станций к эталону -9.00 LUFS"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_LOCAL_PREGAIN), Tr("tooltip.effect.local_pregain", L"При запуске локального трека использовать измеренную поправку вместо динамической LUFS"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_LIMITER_GAIN_RIDER), Tr("tooltip.effect.gain_rider", L"Контролировать пики и удерживать комфортный уровень сигнала"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_MINIMIZE_TO_TRAY), Tr("tooltip.program.minimize_to_tray", L"При нажатии кнопки свернуть прятать программу в трей"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_SHOW_TRACK_TOAST), Tr("tooltip.program.show_track_toast", L"Когда программа в трее или компактном режиме, показывать обложку при смене трека"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_COMPACT_ALWAYS_ON_TOP), Tr("tooltip.program.compact_always_on_top", L"В компактном режиме держать окно поверх других окон"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_CHECK_COMPACT_WITHOUT_SPECTRUM), Tr("tooltip.program.compact_without_spectrum", L"Скрыть спектрограмму в компактном режиме и оставить строку текущего трека с кнопками"));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDC_COMBO_SPECTRUM_STYLE), Tr("tooltip.spectrum.style", L"Выбрать вид спектра для обычного и компактного режимов."));
    AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDOK), Tr("tooltip.settings.ok", L"Сохранить настройки и закрыть окно"));
}

static std::wstring TranslateFfmpegStatusLine(const std::string& line)
{
    const std::string lower = ToLowerAsciiCopy(line);

    if (lower.find("http/1.1 200 ok") != std::string::npos) {
        return TrString("status.http_ok", L"Чтение заголовков (HTTP/1.1 200 OK)");
    }
    if (lower.find("reconnect") != std::string::npos || lower.find("retry") != std::string::npos) {
        return TrString("status.ffmpeg_reconnect", L"FFmpeg: переподключение к потоку...");
    }
    if (lower.find("timed out") != std::string::npos || lower.find("timeout") != std::string::npos) {
        return TrString("status.ffmpeg_timeout", L"FFmpeg: таймаут сети / ожидание переподключения");
    }
    if (lower.find("metadata") != std::string::npos || lower.find("icy") != std::string::npos) {
        return TrString("status.ffmpeg_icy_metadata", L"FFmpeg: ICY / metadata");
    }
    if (lower.find("http") != std::string::npos && lower.find("request") != std::string::npos) {
        return TrString("status.http_request", L"Подключение к URL (HTTP request...)");
    }
    if (lower.find("error") != std::string::npos || lower.find("failed") != std::string::npos) {
        return TrString("status.ffmpeg_prefix", L"FFmpeg: ") + utf8_to_wstring(line);
    }

    return TrString("status.ffmpeg_prefix", L"FFmpeg: ") + utf8_to_wstring(line);
}

static void FfmpegLogCallback(void* avcl, int level, const char* fmt, va_list vl)
{
    UNREFERENCED_PARAMETER(avcl);

    if (!running.load() && !g_playbackThreadRunning.load()) {
        return;
    }
    if (level > AV_LOG_INFO) {
        return;
    }

    char line[1024] = {};
    int printPrefix = 1;
    av_log_format_line(avcl, level, fmt, vl, line, sizeof(line), &printPrefix);

    std::string text = TrimAsciiCopy(line);
    if (text.empty()) {
        return;
    }

    std::string lower = ToLowerAsciiCopy(text);
    if (IsNoisyFfmpegAdvisoryLine(lower)) {
        return;
    }
    if (g_suppressFfmpegDecoderLog.load() && IsNoisyFfmpegDecoderLine(lower)) {
        return;
    }

    if (level <= AV_LOG_WARNING) {
        std::lock_guard<std::mutex> lock(g_ffmpegStatusMutex);
        if (text != g_lastFfmpegLogRaw) {
            g_lastFfmpegLogRaw = text;
            LogToUI(std::string("FFmpeg[") + FfmpegLogLevelName(level) + "]: " + text);
        }
    }

    if (!IsInterestingFfmpegStatusLine(lower)) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_ffmpegStatusMutex);
        if (text == g_lastFfmpegStatusRaw) {
            return;
        }
        g_lastFfmpegStatusRaw = text;
    }

    PostFfmpegStatus(TranslateFfmpegStatusLine(text));
}

// Global callback for EnumChildWindows to set font
extern "C" BOOL CALLBACK SetChildFontProc(HWND hChild, LPARAM lParam) {
    SendMessage(hChild, WM_SETFONT, (WPARAM)lParam, TRUE);
    return TRUE;
}

// Function prototypes
void StartPlaybackThread(const char* url);
static unsigned long QueuePlaybackRequest(PlaybackRequest request);
void StopPlayback(bool resetDisplayedBitrate);
static void StopPlaybackAsync();
void UpdatePlayingIndicator(int oldIndex, int newIndex);
static void ActivateStationPlaylistRow(HWND hDlg, int row);
static void OpenStationPlaylist(HWND hDlg, std::wstring path, bool refresh = false);
void PlayAtIndex(int index, bool resetReconnect = true);
//для управления таймером метаданных
void StartMetadataTimer();
void StopMetadataTimer();

struct FluentPalette {
    COLORREF paper, panel, ink, subtle, line, accent, selected, onAccent, warning;
    bool highContrast = false;
};

static FluentPalette g_fluent = {};
static UINT g_fluentDpi = 96;
static HFONT g_hFluentSmallFont = nullptr;
static HFONT g_hFluentListHeadingFont = nullptr;
static HFONT g_hFluentHistoryTimeFont = nullptr;
static HFONT g_hFluentStationNameFont = nullptr;
static HFONT g_hFluentVolumeFont = nullptr;
static HFONT g_hCompactTextFont = nullptr;
static HBRUSH g_hFluentPaper = nullptr;
static HICON g_hFluentFolderIcon = nullptr;
static HICON g_hFluentPlaylistIcon = nullptr;
static ULONG_PTR g_fluentGdiToken = 0;
static constexpr int kFluentTopPadding = 14;
static constexpr int kFluentSidePadding = 8;
static constexpr int kFluentListOutlineRadius = 6;
static constexpr int kFluentListPaneInset = 3;
static constexpr int kFluentListTabHeight = 32;
static constexpr bool kDrawFluentFocusRect = false;
static constexpr int kFluentListTabGap = 4;
static constexpr int kFluentListTabTopInset = 2;
static constexpr int kFluentListTabBottomInset = 5;
static constexpr int kFluentStatusHeight = 27;
static constexpr int kFluentTransportButtonHeight = 32;
static constexpr int kFluentSpectrumHeight = 95;
static constexpr int kFluentRowHeight = 22;
static constexpr int kFluentMediaThumbnailSize = 64;
static constexpr wchar_t kTrackThumbnailPlaceholderGlyph[] = L"\uE8D6";
static constexpr int kFluentMediaRowHeight = kFluentMediaThumbnailSize + 5;
static constexpr int kFluentCatalogTileSize = 48;
static constexpr int kFluentCatalogRowHeight = kFluentCatalogTileSize + 6;
static constexpr int kFluentFolderButtonSize = 34;
static constexpr int kFluentFolderToolbarHeight = 38;
static constexpr int kFluentBrowseIconSize = 24;
static constexpr int kFluentBrowseControlRadius = 6;
static constexpr int kFluentLocalSeekHeight = 54;
static constexpr int kFluentLocalSeekExtraTopPadding = 4;
static void SyncLocalSeek(HWND hDlg);
static void RequestVisibleLocalTracks(HWND list);
static RECT g_fluentListPane = {};
static RECT g_fluentBrowseToolbar = {};
struct StationThumbnailEntry {
    std::vector<uint32_t> pixels;
    ULONGLONG retryAfter = 0;
    bool freshPlaybackArtwork = false;
};
static constexpr ULONGLONG kStationLogoRetryDelayMs = 60'000;
static std::map<std::wstring, StationThumbnailEntry> g_stationLogos;
static std::map<std::wstring, StationThumbnailEntry> g_stationTrackCovers;
static std::map<std::wstring, StationThumbnailEntry> g_stationSearchedLogos;
static std::vector<StationThumbnailRequest> g_visibleThumbnailRequests;

static int FluentPx(int pixels)
{
    return MulDiv(pixels, g_fluentDpi, 96);
}

static int FluentLargePx(int pixels)
{
    return MulDiv(pixels, 13 * g_fluentDpi, 960);
}

static int FluentMainCoverWidth(int clientWidth)
{
    return (clientWidth - 3 * FluentPx(kFluentSidePadding)) * 53 / 100;
}

static COLORREF MixFluentColors(COLORREF color, COLORREF base, int strength)
{
    const auto blend = [strength](int channel, int background) {
        return (channel * strength + background * (100 - strength)) / 100;
    };
    return RGB(blend(GetRValue(color), GetRValue(base)), blend(GetGValue(color), GetGValue(base)),
        blend(GetBValue(color), GetBValue(base)));
}

static void ApplyFluentPalette(HWND hDlg)
{
    DWORD light = 1;
    DWORD size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);

    HIGHCONTRASTW contrast = { sizeof(contrast) };
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON);
    if (highContrast) {
        g_fluent = { GetSysColor(COLOR_WINDOW), GetSysColor(COLOR_BTNFACE),
            GetSysColor(COLOR_WINDOWTEXT), GetSysColor(COLOR_WINDOWTEXT), GetSysColor(COLOR_BTNSHADOW),
            GetSysColor(COLOR_HIGHLIGHT), GetSysColor(COLOR_BTNFACE), GetSysColor(COLOR_HIGHLIGHTTEXT),
            GetSysColor(COLOR_WINDOWTEXT), true };
    }
    else if (light) {
        g_fluent = { RGB(250,251,252), RGB(240,243,244), RGB(22,35,41),
            RGB(83,100,106), RGB(220,228,230), RGB(7,109,128), RGB(221,234,237), RGB(250,251,252), RGB(156,83,88) };
    }
    else {
        g_fluent = { RGB(28,33,37), RGB(35,42,47), RGB(240,245,244),
            RGB(174,189,191), RGB(59,71,75), RGB(123,215,229), RGB(39,55,60), RGB(28,33,37), RGB(216,149,152) };
    }

    if (g_hFluentPaper) DeleteObject(g_hFluentPaper);
    g_hFluentPaper = CreateSolidBrush(g_fluent.paper);
    SetFluentSurfaceColor(g_fluent.paper);
    const BOOL darkCaption = !light && !highContrast;
    DwmSetWindowAttribute(hDlg, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkCaption, sizeof(darkCaption));
    const COLORREF caption = highContrast ? 0xFFFFFFFF : g_fluent.paper;
    const COLORREF captionText = highContrast ? 0xFFFFFFFF : g_fluent.ink;
    DwmSetWindowAttribute(hDlg, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
    DwmSetWindowAttribute(hDlg, 36 /* DWMWA_TEXT_COLOR */, &captionText, sizeof(captionText));
    const COLORREF eqPanel = highContrast ? g_fluent.paper : g_fluent.panel;
    SetParametricEqPalette({
        g_fluent.paper, eqPanel, highContrast ? eqPanel : g_fluent.selected,
        g_fluent.ink, g_fluent.subtle,
        highContrast ? MixFluentColors(g_fluent.ink, eqPanel, 20) : g_fluent.line,
        highContrast ? g_fluent.ink : g_fluent.accent,
        MixFluentColors(g_fluent.subtle, eqPanel, 35),
        MixFluentColors(g_fluent.subtle, eqPanel, 30),
        darkCaption != FALSE, highContrast });
    ListView_SetBkColor(GetDlgItem(hDlg, IDC_LIST_URL), g_fluent.paper);
    ListView_SetTextColor(GetDlgItem(hDlg, IDC_LIST_URL), g_fluent.ink);
    RedrawWindow(hDlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

struct FluentHighlight {
    COLORREF fill, ink;
};

static FluentHighlight GetFluentHighlight(bool hot, bool pressed = false)
{
    if (g_fluent.highContrast) return { g_fluent.accent, g_fluent.onAccent };
    const int strength = pressed ? 36 : hot ? 28 : 20;
    return { MixFluentColors(g_fluent.accent, g_fluent.paper, strength), g_fluent.ink };
}

static HFONT CreateFluentFont(int pixelHeight, int weight = FW_NORMAL)
{
    return CreateFontW(-pixelHeight, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

static void FillFluentRect(HDC dc, const RECT& rc, COLORREF color)
{
    const COLORREF old = SetDCBrushColor(dc, color);
    FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetDCBrushColor(dc, old);
}

static void DrawFluentText(HDC dc, RECT rc, const wchar_t* text, HFONT font, COLORREF color, UINT align = DT_LEFT)
{
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;
    const auto oldFont = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
    const int oldMode = SetBkMode(dc, TRANSPARENT);
    const COLORREF oldColor = SetTextColor(dc, color);
    DrawTextW(dc, text, -1, &rc, align | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SetTextColor(dc, oldColor);
    SetBkMode(dc, oldMode);
    SelectObject(dc, oldFont);
}

static void AddFluentRoundedRect(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect, float radius)
{
    const float diameter = (std::min)({ 2 * radius, rect.Width, rect.Height });
    const float rightArc = rect.X + rect.Width - diameter;
    const float bottomArc = rect.Y + rect.Height - diameter;
    path.AddArc(rect.X, rect.Y, diameter, diameter, 180, 90);
    path.AddArc(rightArc, rect.Y, diameter, diameter, 270, 90);
    path.AddArc(rightArc, bottomArc, diameter, diameter, 0, 90);
    path.AddArc(rect.X, bottomArc, diameter, diameter, 90, 90);
    path.CloseFigure();
}

static void FillFluentShape(HDC dc, const RECT& rc, COLORREF color, int radius)
{
    const LONG width = rc.right - rc.left;
    const LONG height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) return;
    if (!g_fluentGdiToken || radius <= 0) {
        FillFluentRect(dc, rc, color);
        return;
    }

    Gdiplus::GraphicsPath path;
    AddFluentRoundedRect(path, { static_cast<float>(rc.left), static_cast<float>(rc.top),
        static_cast<float>(width), static_cast<float>(height) }, static_cast<float>(radius));

    Gdiplus::Graphics graphics(dc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::SolidBrush brush(Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color)));
    graphics.FillPath(&brush, &path);
}

static std::wstring g_coverTrackTitle;
static std::wstring g_coverTrackSubtitle;
static std::optional<std::pair<std::wstring, std::wstring>> g_restoredLocalCoverLabels;
static constexpr COLORREF kCoverPlaceholderFill = RGB(17, 22, 21);
static constexpr COLORREF kCoverPlaceholderInk = RGB(192, 213, 216);
static constexpr wchar_t kCoverPlaceholderGlyph[] = L"\uE95E";
static std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> g_coverLabelsTexture(nullptr, SDL_DestroyTexture);
static int g_coverLabelsWidth = 0;
static int g_coverLabelsHeight = 0;

void ReleaseMainCoverTrackLabels()
{
    g_coverLabelsTexture.reset();
}

static std::pair<std::wstring, std::wstring> LocalCoverLabels(const LocalTrackInfo& info)
{
    auto subtitle = info.artist;
    if (!info.album.empty()) {
        if (!subtitle.empty()) subtitle += L" \u00B7 ";
        subtitle += info.album;
    }
    return { info.title, std::move(subtitle) };
}

static void RefreshCoverTrackLabels(HWND hDlg, bool redraw)
{
    // Keep the current caption while the next local file still has only a provisional name.
    if (g_localMode && !g_localTrackInfoReady) return;

    std::wstring title;
    std::wstring subtitle;
    if (g_localMode) {
        auto labels = LocalCoverLabels(g_localNowPlaying);
        title = std::move(labels.first);
        subtitle = std::move(labels.second);
    }
    else if (g_restoredLocalCoverLabels) {
        title = g_restoredLocalCoverLabels->first;
        subtitle = g_restoredLocalCoverLabels->second;
    }
    else {
        title = GetNowPlayingTitleText();
        const auto separator = g_nowPlayingTitle.find(L" - ");
        if (separator != std::wstring::npos && separator > 0 && separator + 3 < title.size()) {
            subtitle = title.substr(0, separator);
            title.erase(0, separator + 3);
        }
        if (!g_nowPlayingTitle.empty()) {
            const auto* active = ActiveStation();
            const std::wstring station = active ? GetPlaylistDisplayName(*active) : std::wstring{};
            if (!station.empty()) {
                if (!subtitle.empty()) subtitle += L" \u00B7 ";
                subtitle += station;
            }
        }
    }
    if (title == g_coverTrackTitle && subtitle == g_coverTrackSubtitle) return;

    g_coverTrackTitle = std::move(title);
    g_coverTrackSubtitle = std::move(subtitle);
    g_coverLabelsTexture.reset();
    if (!redraw || CompactModeIsActive() || !IsWindowVisible(hDlg) || IsIconic(hDlg)) return;
    if (getCoverRendererWindow()) {
        redrawCoverImage(hDlg);
    }
    else if (HWND cover = GetDlgItem(hDlg, IDC_STATIC_IMG)) {
        InvalidateRect(cover, nullptr, FALSE);
    }
}

static void PaintCoverTrackLabels(Gdiplus::Graphics& graphics, int width, int height)
{
    const float inset = static_cast<float>(FluentPx(12));
    const float padX = static_cast<float>(FluentPx(10));
    const float padY = static_cast<float>(FluentPx(4));
    const float maxTextWidth = width - 2 * (inset + padX);
    if (maxTextWidth <= 0) return;

    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    Gdiplus::SolidBrush background(Gdiplus::Color(0xE0DDEAEDu));
    Gdiplus::SolidBrush titleForeground(Gdiplus::Color(0xFF153A3Au));
    Gdiplus::SolidBrush subtitleForeground(Gdiplus::Color(0xFF365656u));

    Gdiplus::StringFormat format;
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    float bottom = height - inset;
    const auto drawLabel = [&](const std::wstring& text, int size, bool allowWrap,
        const Gdiplus::Brush& foreground) {
        if (text.empty()) return;
        const Gdiplus::Font font(L"Segoe UI", static_cast<float>(size), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        if (font.GetLastStatus() != Gdiplus::Ok) return;
        const int length = static_cast<int>(text.size());
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsLineLimit);
        Gdiplus::RectF measured;
        graphics.MeasureString(text.c_str(), length, &font, Gdiplus::PointF(), &format, &measured);
        const float preferredWidth = std::ceil(measured.Width) + FluentPx(2);
        const float textWidth = (std::min)(preferredWidth, maxTextWidth);
        const float lineHeight = std::ceil(font.GetHeight(&graphics)) + 1;
        const bool wrap = allowWrap && preferredWidth > maxTextWidth && bottom >= lineHeight * 2 + 2 * padY;
        const float textHeight = wrap ? lineHeight * 2 : lineHeight;
        const float top = bottom - textHeight - 2 * padY;
        if (top < 0) return;

        Gdiplus::GraphicsPath path;
        AddFluentRoundedRect(path, { inset, top, textWidth + 2 * padX, bottom - top },
            static_cast<float>(FluentPx(12)));
        graphics.FillPath(&background, &path);
        if (wrap) format.SetFormatFlags(Gdiplus::StringFormatFlagsLineLimit);
        graphics.DrawString(text.c_str(), length, &font,
            { inset + padX, top + padY, textWidth, textHeight }, &format, &foreground);
        bottom = top - FluentPx(4);
    };
    drawLabel(g_coverTrackSubtitle, FluentPx(16), false, subtitleForeground);
    drawLabel(g_coverTrackTitle, FluentPx(19), true, titleForeground);
}

void DrawMainCoverTrackLabels(SDL_Renderer* renderer, int width, int height)
{
    if (!g_fluentGdiToken || width <= 0 || height <= 0 || g_coverTrackTitle.empty()) return;
    const int overlayHeight = (std::min)(height, FluentPx(112));
    if (!g_coverLabelsTexture || width != g_coverLabelsWidth || overlayHeight != g_coverLabelsHeight) {
        // Draw only the caption area. SDL composites its alpha over the current cover.
        std::vector<Uint32> pixels(static_cast<size_t>(width) * overlayHeight, 0);
        const int stride = width * static_cast<int>(sizeof(Uint32));
        Gdiplus::Bitmap bitmap(width, overlayHeight, stride, PixelFormat32bppARGB,
            reinterpret_cast<BYTE*>(pixels.data()));
        if (bitmap.GetLastStatus() != Gdiplus::Ok) return;
        {
            Gdiplus::Graphics graphics(&bitmap);
            PaintCoverTrackLabels(graphics, width, overlayHeight);
        }
        decltype(g_coverLabelsTexture) texture(
            SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, width, overlayHeight),
            SDL_DestroyTexture);
        if (!texture || SDL_UpdateTexture(texture.get(), nullptr, pixels.data(), stride) != 0 ||
            SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND) != 0) return;
        g_coverLabelsTexture = std::move(texture);
        g_coverLabelsWidth = width;
        g_coverLabelsHeight = overlayHeight;
    }
    const SDL_Rect bounds = { 0, height - overlayHeight, width, overlayHeight };
    SDL_RenderCopy(renderer, g_coverLabelsTexture.get(), nullptr, &bounds);
}

bool DrawMainCoverPlaceholder(SDL_Renderer* renderer, int width, int height)
{
    if (SDL_SetRenderDrawColor(renderer, GetRValue(kCoverPlaceholderFill), GetGValue(kCoverPlaceholderFill),
            GetBValue(kCoverPlaceholderFill), 255) != 0 || SDL_RenderClear(renderer) != 0) return false;
    if (!g_fluentGdiToken) return true;

    const int side = (std::min)({ width, height, FluentLargePx(32) });
    if (side <= 0) return true;
    const int stride = side * static_cast<int>(sizeof(Uint32));
    std::vector<Uint32> pixels(static_cast<size_t>(side) * side, 0);
    Gdiplus::Bitmap bitmap(side, side, stride, PixelFormat32bppARGB, reinterpret_cast<BYTE*>(pixels.data()));
    if (bitmap.GetLastStatus() != Gdiplus::Ok) return true;
    {
        Gdiplus::Graphics graphics(&bitmap);
        graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        DrawUiIcon(graphics, { 0, 0, side, side }, kCoverPlaceholderGlyph[0],
            static_cast<float>(FluentLargePx(16)), kCoverPlaceholderInk);
    }

    const std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> glyph(
        SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, side, side),
        SDL_DestroyTexture);
    if (glyph && SDL_UpdateTexture(glyph.get(), nullptr, pixels.data(), stride) == 0 &&
        SDL_SetTextureBlendMode(glyph.get(), SDL_BLENDMODE_BLEND) == 0) {
        const SDL_Rect bounds = { (width - side) / 2, (height - side) / 2, side, side };
        SDL_RenderCopy(renderer, glyph.get(), nullptr, &bounds);
    }
    return true;
}

bool DrawMainCoverOutline(SDL_Renderer* renderer, int width, int height, int radius)
{
    if (width <= 1 || height <= 1) return true;

    std::vector<Uint32> pixels(static_cast<size_t>(width) * height, 0);
    const int stride = width * static_cast<int>(sizeof(Uint32));
    {
        Gdiplus::Bitmap bitmap(width, height, stride, PixelFormat32bppARGB,
            reinterpret_cast<BYTE*>(pixels.data()));
        if (bitmap.GetLastStatus() != Gdiplus::Ok) return false;
        Gdiplus::Graphics graphics(&bitmap);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

        constexpr float strokeWidth = 1.0f;
        constexpr float inset = strokeWidth / 2.0f;
        const Gdiplus::RectF bounds(inset, inset, width - strokeWidth, height - strokeWidth);
        const float outerRadius = static_cast<float>((std::min)({ radius, width / 2, height / 2 }));
        Gdiplus::GraphicsPath path;
        if (outerRadius > inset) {
            AddFluentRoundedRect(path, bounds, outerRadius - inset);
        }
        else {
            path.AddRectangle(bounds);
        }

        Gdiplus::Pen pen(Gdiplus::Color(191, GetRValue(g_fluent.line),
            GetGValue(g_fluent.line), GetBValue(g_fluent.line)), strokeWidth);
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        if (graphics.DrawPath(&pen, &path) != Gdiplus::Ok) return false;
    }

    const std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> texture(
        SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, width, height),
        SDL_DestroyTexture);
    return texture && SDL_UpdateTexture(texture.get(), nullptr, pixels.data(), stride) == 0 &&
        SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND) == 0 &&
        SDL_RenderCopy(renderer, texture.get(), nullptr, nullptr) == 0;
}

static void DrawFluentListOutline(HDC dc, const RECT& rc, int radius)
{
    if (g_fluentGdiToken && rc.right - rc.left > 1 && rc.bottom - rc.top > 1) {
        Gdiplus::GraphicsPath path;
        AddFluentRoundedRect(path, { rc.left + 0.5f, rc.top + 0.5f,
            static_cast<float>(rc.right - rc.left - 1), static_cast<float>(rc.bottom - rc.top - 1) },
            static_cast<float>(radius));
        Gdiplus::Graphics graphics(dc);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        Gdiplus::Pen pen(Gdiplus::Color(255, GetRValue(g_fluent.line),
            GetGValue(g_fluent.line), GetBValue(g_fluent.line)), 1.0f);
        graphics.DrawPath(&pen, &path);
    }
    else {
        const COLORREF oldColor = SetDCBrushColor(dc, g_fluent.line);
        FrameRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetDCBrushColor(dc, oldColor);
    }
}

static int FluentMediaRowHeight(HWND list)
{
    RECT row = {};
    return ListView_GetItemRect(list, 0, &row, LVIR_BOUNDS)
        ? row.bottom - row.top : FluentPx(kFluentMediaRowHeight);
}

static void InvalidateStationRow(HWND list, int index)
{
    RECT row = {}, client = {};
    if (!list || index < 0 || !ListView_GetItemRect(list, index, &row, LVIR_BOUNDS) ||
        !GetClientRect(list, &client)) return;
    row.left = client.left;
    row.right = client.right;
    if (IntersectRect(&row, &row, &client)) InvalidateRect(list, &row, FALSE);
}

static void LayoutBrowseToolbar(HWND hDlg, int add, int back, int refresh, int label, bool inside)
{
    const auto& bar = g_fluentBrowseToolbar;
    if (IsRectEmpty(&bar)) return;
    const int gap = FluentPx(4);
    const int height = FluentPx(kFluentFolderButtonSize);
    const int buttonWidth = (std::min)(height, (std::max)(0, (static_cast<int>(bar.right - bar.left) - 4 * gap) / 2));
    const int y = bar.top + (bar.bottom - bar.top - height) / 2;
    const int refreshX = bar.right - gap - buttonWidth;
    const int backX = refreshX - gap - buttonWidth;
    const int labelX = bar.left + gap;
    const int labelRight = (inside ? backX : refreshX) - gap;
    const auto place = [&](int id, int x, int width) {
        SetWindowPos(GetDlgItem(hDlg, id), nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
    };
    place(add, refreshX, buttonWidth);
    place(back, backX, buttonWidth);
    place(refresh, refreshX, buttonWidth);
    place(label, labelX, (std::max)(0, labelRight - labelX));
}

static void LayoutLocalFolderToolbar(HWND hDlg)
{
    LayoutBrowseToolbar(hDlg, IDC_FOLDER_ADD, IDC_FOLDER_BACK,
        IDC_FOLDER_REFRESH, IDC_FOLDER_LABEL, !g_openLocalFolder.empty());
}

static void LayoutLocalFolderContent(HWND hDlg)
{
    if (CompactModeIsActive() || IsRectEmpty(&g_fluentBrowseToolbar)) return;
    const HWND list = GetDlgItem(hDlg, IDC_FOLDER_LIST);
    const int top = g_fluentBrowseToolbar.bottom;
    const int bottom = g_fluentListPane.bottom - FluentPx(kFluentListPaneInset);
    const int width = g_fluentBrowseToolbar.right - g_fluentBrowseToolbar.left;
    if (bottom <= top) return;
    const int footerHeight = (std::min)(FluentPx(kFluentLocalSeekHeight) +
        FluentPx(kFluentLocalSeekExtraTopPadding), bottom - top - 1);
    const int footerTop = bottom - footerHeight;
    int listHeight = footerTop - top;
    RECT row{};
    // Leave any partial row above the seek panel as empty space.
    if (!g_openLocalFolder.empty() && ListView_GetItemRect(list, 0, &row, LVIR_BOUNDS)) {
        const int rowHeight = row.bottom - row.top;
        if (rowHeight > 0 && rowHeight <= listHeight) listHeight -= listHeight % rowHeight;
    }

    const int left = g_fluentBrowseToolbar.left;
    constexpr UINT flags = SWP_NOACTIVATE | SWP_NOZORDER;
    SetWindowPos(list, nullptr, left, top, width, listHeight, flags);
    SetWindowPos(GetDlgItem(hDlg, IDC_LOCAL_SEEK), nullptr, left, footerTop, width, footerHeight, flags);
}

static void LayoutStationPlaylistToolbar(HWND hDlg)
{
    LayoutBrowseToolbar(hDlg, IDC_PLAYLIST_ADD, IDC_PLAYLIST_BACK,
        IDC_PLAYLIST_REFRESH, IDC_PLAYLIST_LABEL, !g_openStationPlaylist.empty());
}

static void ShowSelectedMainList(HWND hDlg)
{
    if (CompactModeIsActive()) return;
    const HWND tabs = GetDlgItem(hDlg, IDC_MAIN_LIST_TABS);
    const int tab = TabCtrl_GetCurSel(tabs);
    const bool stationTab = tab <= 0;
    const bool insidePlaylist = !g_openStationPlaylist.empty();
    const bool folderTab = tab == 2;
    const bool insideFolder = !g_openLocalFolder.empty();
    if (folderTab) LayoutLocalFolderToolbar(hDlg);
    if (stationTab) LayoutStationPlaylistToolbar(hDlg);
    const auto show = [&](int id, bool visible) {
        const HWND control = GetDlgItem(hDlg, id);
        if (!visible && GetFocus() == control) SetFocus(tabs);
        ShowWindow(control, visible ? SW_SHOWNA : SW_HIDE);
    };
    show(IDC_LIST_URL, stationTab && insidePlaylist);
    show(IDC_PLAYLIST_LIST, stationTab && !insidePlaylist);
    show(IDC_PLAYLIST_ADD, stationTab && !insidePlaylist);
    show(IDC_PLAYLIST_BACK, stationTab && insidePlaylist);
    show(IDC_PLAYLIST_REFRESH, stationTab && insidePlaylist);
    show(IDC_PLAYLIST_LABEL, stationTab);
    auto playlistLabel = insidePlaylist ? std::filesystem::path(g_openStationPlaylist).filename().wstring() :
        TrString("playlists.title", L"Плейлисты");
    if (const auto* entry = FindRadioPlaylist(g_openStationPlaylist); entry && entry->loaded && entry->unavailable) {
        playlistLabel += L" \u00B7 " + TrString("playlists.refresh_error", L"Не удалось обновить");
    }
    SetDlgItemTextW(hDlg, IDC_PLAYLIST_LABEL, playlistLabel.c_str());
    show(IDC_LIST2, tab == 1);
    show(IDC_FOLDER_LIST, folderTab);
    show(IDC_LOCAL_SEEK, folderTab);
    show(IDC_FOLDER_LABEL, folderTab);
    show(IDC_FOLDER_ADD, folderTab && !insideFolder);
    show(IDC_FOLDER_BACK, folderTab && insideFolder);
    show(IDC_FOLDER_REFRESH, folderTab && insideFolder);
    const std::wstring label = insideFolder ? std::filesystem::path(g_openLocalFolder).filename().wstring() :
        Tr("main.folders", L"Папки");
    SetDlgItemTextW(hDlg, IDC_FOLDER_LABEL, label.empty() ? g_openLocalFolder.c_str() : label.c_str());
    SyncLocalSeek(hDlg);
    InvalidateRect(tabs, nullptr, FALSE);
    InvalidateRect(hDlg, &g_fluentListPane, FALSE);
}

static RECT FluentListTabBounds(const RECT& area, int index, int count)
{
    const int width = area.right - area.left;
    if (count <= 0 || width < count) return {};
    const int gaps = count - 1;
    const int gap = gaps ? (std::min)(FluentPx(kFluentListTabGap), (width - count) / gaps) : 0;
    const int tabWidth = (width - gap * gaps) / count;
    const int gapWidth = width - tabWidth * count;
    const int left = area.left + index * tabWidth + (gaps ? index * gapWidth / gaps : 0);
    return { left, area.top + FluentPx(kFluentListTabTopInset),
        left + tabWidth, area.bottom - FluentPx(kFluentListTabBottomInset) };
}

static void PaintFluentListTabs(HWND tabs, HDC dc, const RECT& area)
{
    FillFluentRect(dc, area, g_fluent.paper);

    POINT cursor = {};
    const bool hasCursor = GetCursorPos(&cursor) && ScreenToClient(tabs, &cursor);
    const int selected = TabCtrl_GetCurSel(tabs);
    const int focused = kDrawFluentFocusRect && GetFocus() == tabs &&
        !(SendMessageW(tabs, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS) ? TabCtrl_GetCurFocus(tabs) : -1;
    const int count = TabCtrl_GetItemCount(tabs);
    for (int i = 0; i < count; ++i) {
        RECT bounds = FluentListTabBounds(area, i, count);
        if (IsRectEmpty(&bounds)) continue;
        const bool active = i == selected;
        const bool hovered = hasCursor && PtInRect(&bounds, cursor);
        const auto highlight = GetFluentHighlight(hovered);
        FillFluentShape(dc, bounds, active ? highlight.fill :
            hovered ? g_fluent.selected : g_fluent.panel, FluentPx(kFluentMediaCornerRadius));

        wchar_t label[128] = {};
        TCITEMW item = {};
        item.mask = TCIF_TEXT;
        item.pszText = label;
        item.cchTextMax = static_cast<int>(_countof(label));
        TabCtrl_GetItem(tabs, i, &item);
        RECT text = bounds;
        InflateRect(&text, -FluentPx(4), 0);
        DrawFluentText(dc, text, label, active ? g_hFluentListHeadingFont : hListboxFont,
            active ? highlight.ink : hovered ? g_fluent.ink : g_fluent.subtle, DT_CENTER);
        if (i == focused) {
            InflateRect(&bounds, -FluentPx(3), -FluentPx(3));
            DrawFocusRect(dc, &bounds);
        }
    }
}

static LRESULT CALLBACK FluentListTabsProc(HWND tabs, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint = {};
        const HDC dc = BeginPaint(tabs, &paint);
        RECT area = {};
        GetClientRect(tabs, &area);
        const HDC buffer = CreateCompatibleDC(dc);
        const HBITMAP bitmap = buffer && !IsRectEmpty(&area) ?
            CreateCompatibleBitmap(dc, area.right, area.bottom) : nullptr;
        if (bitmap) {
            const HGDIOBJ old = SelectObject(buffer, bitmap);
            PaintFluentListTabs(tabs, buffer, area);
            BitBlt(dc, 0, 0, area.right, area.bottom, buffer, 0, 0, SRCCOPY);
            SelectObject(buffer, old);
            DeleteObject(bitmap);
        }
        else PaintFluentListTabs(tabs, dc, area);
        if (buffer) DeleteDC(buffer);
        EndPaint(tabs, &paint);
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        TRACKMOUSEEVENT leave = { sizeof(leave), TME_LEAVE, tabs, 0 };
        TrackMouseEvent(&leave);
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) {
        RECT area = {};
        GetClientRect(tabs, &area);
        const POINT cursor = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        lParam = MAKELPARAM(-1, -1);
        const int count = TabCtrl_GetItemCount(tabs);
        // Translate the painted button to the native tab to keep its selection behavior.
        for (int i = 0; i < count; ++i) {
            const RECT bounds = FluentListTabBounds(area, i, count);
            if (!PtInRect(&bounds, cursor)) continue;
            RECT native = {};
            if (TabCtrl_GetItemRect(tabs, i, &native)) {
                lParam = MAKELPARAM((native.left + native.right) / 2, (native.top + native.bottom) / 2);
            }
            break;
        }
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(tabs, FluentListTabsProc, subclassId);
    const LRESULT result = DefSubclassProc(tabs, msg, wParam, lParam);
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_UPDATEUISTATE ||
        msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE || msg == WM_ENABLE || msg == TCM_SETCURSEL) {
        InvalidateRect(tabs, nullptr, FALSE);
    }
    return result;
}

static void LayoutFluentMainWindow(HWND hDlg)
{
    RECT rc = {};
    GetClientRect(hDlg, &rc);
    const int margin = FluentPx(kFluentTopPadding);
    const int sidePadding = FluentPx(kFluentSidePadding);
    const int spectrumHeight = FluentPx(kFluentSpectrumHeight);
    const int tabHeight = FluentPx(kFluentListTabHeight);
    const int statusHeight = FluentLargePx(kFluentStatusHeight);
    const int buttonHeight = FluentLargePx(kFluentTransportButtonHeight);
    const int statusTop = rc.bottom - statusHeight;
    const int availableArtHeight = statusTop - margin - spectrumHeight - 2 * sidePadding;
    const int artSize = (std::min)(FluentMainCoverWidth(rc.right), availableArtHeight);
    const int spectrumY = margin + artSize + sidePadding;
    const int buttonY = statusTop - sidePadding - buttonHeight;
    const int paneBottom = buttonY - sidePadding;
    const int tabsY = margin - FluentPx(kFluentListTabTopInset);
    const int paneY = tabsY + tabHeight;
    const int rightX = artSize + 2 * sidePadding;
    const int rightWidth = rc.right - sidePadding - rightX;
    const int paneInset = FluentPx(kFluentListPaneInset);
    const int listX = rightX + paneInset;
    const int listWidth = rightWidth - 2 * paneInset;
    const int listTop = paneY + paneInset;
    const int listBottom = paneBottom - paneInset;
    const int listRoom = listBottom - listTop;
    const int folderToolbar = FluentPx(kFluentFolderToolbarHeight);
    if (listWidth <= 0 || listRoom <= folderToolbar) return;
    const int measuredHistoryHeight = static_cast<int>(SendDlgItemMessageW(hDlg, IDC_LIST2, LB_GETITEMHEIGHT, 0, 0));
    const int historyRowHeight = measuredHistoryHeight > 0 ? measuredHistoryHeight : FluentLargePx(kFluentRowHeight);
    const int historyHeight = listRoom < historyRowHeight ? listRoom : listRoom / historyRowHeight * historyRowHeight;
    g_fluentListPane = { rightX, paneY, rightX + rightWidth, paneBottom };

    const auto place = [&](int id, int x, int y, int w, int height) {
        SetWindowPos(GetDlgItem(hDlg, id), nullptr, x, y, w, height, SWP_NOACTIVATE | SWP_NOZORDER);
    };
    place(IDC_STATIC_IMG, sidePadding, margin, artSize, artSize);
    place(IDC_STATIC_SDL, sidePadding, spectrumY, artSize, spectrumHeight);
    place(IDC_MAIN_LIST_TABS, rightX, tabsY, rightWidth, tabHeight);
    TabCtrl_SetItemSize(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS),
        (std::max)(1, (rightWidth - FluentPx(8)) / 3), tabHeight - FluentPx(4));
    place(IDC_LIST2, listX, listTop, listWidth, historyHeight);
    const int browseListTop = listTop + folderToolbar;
    const int browseListHeight = listBottom - browseListTop;
    g_fluentBrowseToolbar = { listX, listTop, listX + listWidth, browseListTop };
    place(IDC_LIST_URL, listX, browseListTop, listWidth, browseListHeight);
    place(IDC_PLAYLIST_LIST, listX, browseListTop, listWidth, browseListHeight);
    LayoutLocalFolderContent(hDlg);
    LayoutLocalFolderToolbar(hDlg);
    LayoutStationPlaylistToolbar(hDlg);
    place(IDC_STATIC_NOW_PLAYING_BAR, 0, statusTop, rc.right, statusHeight);

    const int scrollWidth = GetSystemMetricsForDpi(SM_CXVSCROLL, g_fluentDpi);
    const int columnWidth = listWidth - scrollWidth;
    const HWND list = GetDlgItem(hDlg, IDC_LIST_URL);
    const HWND folders = GetDlgItem(hDlg, IDC_FOLDER_LIST);
    if (columnWidth > 0 && ListView_GetColumnWidth(folders, 0) != columnWidth) {
        const int topIndex = ListView_GetTopIndex(folders);
        ListView_SetColumnWidth(folders, 0, columnWidth);
        const int delta = topIndex - ListView_GetTopIndex(folders);
        if (delta) ListView_Scroll(folders, 0, delta * FluentMediaRowHeight(folders));
    }
    const HWND catalog = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
    if (columnWidth > 0 && ListView_GetColumnWidth(catalog, 0) != columnWidth) {
        ListView_SetColumnWidth(catalog, 0, columnWidth);
    }
    if (columnWidth > 0 && ListView_GetColumnWidth(list, 0) != columnWidth) {
        const int topIndex = ListView_GetTopIndex(list);
        ListView_SetColumnWidth(list, 0, columnWidth);
        const int delta = topIndex - ListView_GetTopIndex(list);
        if (delta) ListView_Scroll(list, 0, delta * FluentMediaRowHeight(list));
    }

    constexpr struct {
        int id;
        int width;
    } controls[] = {
        { IDC_ST_SETTING, 32 }, { IDC_BUTTON_EQ, 32 },
        { IDC_BUTTON_VOLUME, kFluentTransportButtonHeight }, { IDC_BUTTON_REV, 32 }, { IDC_BUTTON_PP, 40 },
        { IDC_BUTTON_FORV, 32 }, { IDC_BUTTON_PREVIOUS_STATION, 32 },
        { IDC_BUTTON_REC, 32 }
    };
    const int buttonGap = FluentPx(8);
    int controlsWidth = (static_cast<int>(_countof(controls)) - 1) * buttonGap;
    for (const auto& control : controls) controlsWidth += FluentLargePx(control.width);

    const int transportWidth = (std::min)(controlsWidth, rightWidth);
    const int transportX = rightX + (rightWidth - transportWidth) / 2;
    int offset = 0;
    for (const auto& control : controls) {
        const int width = FluentLargePx(control.width);
        const int left = MulDiv(offset, transportWidth, controlsWidth);
        const int right = MulDiv(offset + width, transportWidth, controlsWidth);
        place(control.id, transportX + left, buttonY, right - left, buttonHeight);
        offset += width + buttonGap;
    }
}

static void DrawFluentChrome(HWND hDlg, HDC dc)
{
    RECT rc = {};
    GetClientRect(hDlg, &rc);
    FillFluentRect(dc, rc, g_fluent.paper);

    const int tab = TabCtrl_GetCurSel(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS));
    if ((tab <= 0 || tab == 2) && !IsRectEmpty(&g_fluentBrowseToolbar)) {
        FillFluentRect(dc, g_fluentBrowseToolbar, g_fluent.panel);
    }

    if (!IsRectEmpty(&g_fluentListPane)) {
        DrawFluentListOutline(dc, g_fluentListPane, FluentPx(kFluentListOutlineRadius));
    }
}

// Прототип функции обработки сообщений диалога
INT_PTR CALLBACK DialogProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam);
INT_PTR CALLBACK AboutDialogProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam);

static void PositionPlayingStation(HWND hListView, int index)
{
    const int itemCount = hListView ? ListView_GetItemCount(hListView) : 0;
    if (index < 0 || index >= itemCount) {
        return;
    }

    ListView_EnsureVisible(hListView, index, FALSE);

    const int topVisible = ListView_GetTopIndex(hListView);
    if (topVisible < 0) {
        return;
    }

    if (index > 0 && index == topVisible) {
        SendMessageW(hListView, WM_VSCROLL, MAKEWPARAM(SB_LINEUP, 0), 0);
        return;
    }

    if (index + 1 >= itemCount) {
        return;
    }

    const int visibleCount = ListView_GetCountPerPage(hListView);
    if (visibleCount <= 0) {
        return;
    }

    const int bottomVisible = min(topVisible + visibleCount - 1, itemCount - 1);
    if (index != bottomVisible) {
        return;
    }

    SendMessageW(hListView, WM_VSCROLL, MAKEWPARAM(SB_LINEDOWN, 0), 0);
}

void UpdatePlayingIndicator(int oldIndex, int newIndex)
{
    HWND list = GetDlgItem(g_hMainWnd, IDC_LIST_URL);
    InvalidateStationRow(list, oldIndex);
    InvalidateStationRow(list, newIndex);
    InvalidateNowPlayingBar(g_hMainWnd);
}

static bool ShowMainArtwork(HWND hDlg, const char* filename,
    CoverArtworkKind kind = CoverArtworkKind::TrackCover, bool notifyTrack = false,
    const std::vector<uint8_t>* embedded = nullptr)
{
    const bool compact = CompactModeIsActive();
    const bool loaded = getCoverRendererWindow() ?
        reloadCoverTexture(filename, kind, embedded) : initCoverRenderer(hDlg, filename, kind, embedded);
    if (!loaded) return false;

    CompactModeInstallCoverSubclass(hDlg);
    if (compact) {
        if (HWND cover = getCoverRendererWindow()) ShowWindow(cover, SW_HIDE);
    }
    else {
        ShowWindow(GetDlgItem(hDlg, IDC_STATIC_IMG), SW_HIDE);
    }
    const bool ready = compact || redrawCoverImage(hDlg);
    if (notifyTrack && ready) ShowTrackToastIfNeeded(hDlg);
    return true;
}

static bool ShowCachedStationArtwork(HWND hDlg, const std::wstring& url)
{
    const auto path = FindCachedStationArtwork(url);
    if (path.empty() || !ShowMainArtwork(hDlg, path.c_str(), CoverArtworkKind::StationLogo)) return false;
    g_displayedStationArtworkUrl = url;
    return true;
}

static void ShowRestoredLocalCover(HWND hDlg, const LocalTrackInfo& info, const std::vector<uint8_t>& artwork)
{
    g_restoredLocalCoverLabels = LocalCoverLabels(info);
    RefreshCoverTrackLabels(hDlg, false);
    if ((!artwork.empty() && ShowMainArtwork(hDlg, nullptr, CoverArtworkKind::TrackCover, false, &artwork)) ||
        ShowMainArtwork(hDlg, nullptr, CoverArtworkKind::LocalPlaceholder)) {
        g_displayedStationArtworkUrl.clear();
    }
    else {
        g_restoredLocalCoverLabels.reset();
        RefreshCoverTrackLabels(hDlg, true);
    }
}

static void PlayRadioStation(RadioStationRef target, bool resetReconnect = true)
{
    HWND hListView = GetDlgItem(g_hMainWnd, IDC_LIST_URL);
    if (!hListView || target.url.empty()) return;
    auto* entry = FindRadioPlaylist(target.playlistPath);
    if (!entry || !entry->loaded) return;
    const int row = FindStationRow(entry->stations, target.url, target.rowHint);
    const bool sameStation = SameLocalPath(g_activeRadio.playlistPath, target.playlistPath) &&
        g_activeRadio.url == target.url;
    if (row < 0 && !sameStation) return;
    const PlaylistItem station = row >= 0 ? entry->stations[row] : g_activeRadioFallback;
    const auto streamUrl = wstring_to_utf8(target.url);
    if (streamUrl.empty()) return;

    const bool fromRestoredCover = g_restoredLocalCoverLabels.has_value();
    g_restoredLocalCoverLabels.reset();
    const bool fromLocal = g_localMode;
    if (fromLocal) {
        g_localMode = g_localInProgress = g_localAutoAdvance = false;
        g_localNowPlaying = {};
        g_localTrackInfoReady = false;
        g_nowPlayingTitle.clear();
        g_displayedStationArtworkUrl.clear();
        EnableWindow(GetDlgItem(g_hMainWnd, IDC_BUTTON_REC), TRUE);
        SetupMainDialogTooltips(g_hMainWnd);
        InvalidateRect(GetDlgItem(g_hMainWnd, IDC_FOLDER_LIST), nullptr, FALSE);
        SyncLocalSeek(g_hMainWnd);
    }
    const int oldPlayingIndex = ViewedPlayingRow();
    const bool stationChanged = fromLocal || !sameStation;
    if (stationChanged) {
        g_stationArtworkGeneration = 0;
    }
    if (!sameStation && !g_activeRadio.url.empty()) g_previousRadio = g_activeRadio;

    if (stationChanged) {
        UpdatePlayingIndicator(oldPlayingIndex, -1);
    }

    if (resetReconnect) {
        reconnect_attempts = 0;
    }

    if (stationChanged && g_rec_semafor.load()) {
        StopRecording();
        StartRecording({}, GetRecordingStationName(station), streamUrl, g_playbackGeneration.load() + 1);
    }
    entry->selectedUrl = target.url;
    target.rowHint = row;
    g_activeRadio = std::move(target);
    g_activeRadioFallback = station;
    StartPlaybackThread(streamUrl.c_str());
    const int index = ViewedPlayingRow();
    if (index >= 0 && (stationChanged || oldPlayingIndex != index)) {
        UpdatePlayingIndicator(oldPlayingIndex, index);
        ListView_SetItemState(hListView, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_SetSelectionMark(hListView, index);
        PositionPlayingStation(hListView, index);
    }
    if (stationChanged || fromRestoredCover) {
        g_nowPlayingTitle.clear();
        if (!ShowCachedStationArtwork(g_hMainWnd, g_activeRadio.url) &&
            (fromLocal || fromRestoredCover || !g_displayedStationArtworkUrl.empty())) {
            g_displayedStationArtworkUrl.clear();
            if (!ShowMainArtwork(g_hMainWnd, kCurrentTrackCoverFile)) {
                resetCoverRenderer();
                if (!CompactModeIsActive()) {
                    HWND placeholder = GetDlgItem(g_hMainWnd, IDC_STATIC_IMG);
                    ShowWindow(placeholder, SW_SHOWNA);
                    InvalidateRect(placeholder, nullptr, FALSE);
                }
            }
        }
    }
    InvalidateNowPlayingBar(g_hMainWnd);
}

void PlayAtIndex(int index, bool resetReconnect)
{
    const auto& stations = ViewedStations();
    if (index >= 0 && index < static_cast<int>(stations.size())) {
        PlayRadioStation({ g_openStationPlaylist, stations[index].url, index }, resetReconnect);
    }
}

static HBITMAP CreateMenuGlyphBitmap(HWND hWnd, const wchar_t* glyph)
{
    if (!glyph || !*glyph) {
        return nullptr;
    }

    HDC hdc = GetDC(hWnd);
    if (!hdc) {
        return nullptr;
    }

    const int size = (std::max)(18, GetSystemMetrics(SM_CXMENUCHECK));
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP hBitmap = memDC ? CreateCompatibleBitmap(hdc, size, size) : nullptr;
    HGDIOBJ hOldBitmap = hBitmap ? SelectObject(memDC, hBitmap) : nullptr;

    if (hBitmap) {
        RECT rc = { 0, 0, size, size };
        HBRUSH hBack = CreateSolidBrush(GetSysColor(COLOR_MENU));
        FillRect(memDC, &rc, hBack);
        DeleteObject(hBack);

        DrawUiIcon(memDC, rc, *glyph, MulDiv(12, GetDeviceCaps(hdc, LOGPIXELSY), 72), RGB(35, 35, 35));
    }

    if (hOldBitmap) {
        SelectObject(memDC, hOldBitmap);
    }
    if (memDC) {
        DeleteDC(memDC);
    }
    ReleaseDC(hWnd, hdc);

    return hBitmap;
}

static void SetMenuItemBitmapByCommand(HMENU hMenu, UINT commandId, HBITMAP hBitmap)
{
    if (!hMenu || !hBitmap) {
        return;
    }

    MENUITEMINFOW mii = {};
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_BITMAP;
    mii.hbmpItem = hBitmap;
    SetMenuItemInfoW(hMenu, commandId, FALSE, &mii);
}

static void InvalidateVolumeButton()
{
    if (!g_hVolumeButton) return;

    const int value = static_cast<int>(std::lround(current_volume.load() * 100));
    if (SendMessageW(g_hVolumeButton, TBM_GETPOS, 0, 0) != value) {
        SendMessageW(g_hVolumeButton, TBM_SETPOS, TRUE, value);
    }
    InvalidateRect(g_hVolumeButton, nullptr, FALSE);
}

static void ApplyFluentVolume()
{
    const float volume = static_cast<float>(SendMessageW(g_hVolumeButton, TBM_GETPOS, 0, 0)) / 100.0f;
    if (current_volume.exchange(volume) != volume) {
        UpdateFilterSettings();
    }
    InvalidateVolumeButton();
}

enum class VolumeClick { None, Lower, Raise };

static struct {
    VolumeClick button = VolumeClick::None;
    int wheelRemainder = 0;
    bool hot = false;
} g_fluentVolumeInput;

static constexpr int kFluentVolumeStep = 5;

static void SetFluentVolumePosition(HWND hwnd, int position)
{
    position = (std::clamp)(position, 0, 100);
    if (SendMessageW(hwnd, TBM_GETPOS, 0, 0) == position) return;

    SendMessageW(hwnd, TBM_SETPOS, FALSE, position);
    ApplyFluentVolume();
}

static LRESULT CALLBACK FluentVolumeSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    auto& input = g_fluentVolumeInput;
    const auto position = [&] { return static_cast<int>(SendMessageW(hwnd, TBM_GETPOS, 0, 0)); };

    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK: {
        if (input.button != VolumeClick::None) return 0;
        const bool left = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK;
        SetFocus(hwnd);
        SetCapture(hwnd);
        if (GetCapture() != hwnd) return 0;
        input.button = left ? VolumeClick::Raise : VolumeClick::Lower;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE: {
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        const POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const bool hot = PtInRect(&bounds, point) != FALSE;
        if (hot != input.hot) {
            input.hot = hot;
            if (hot) {
                TRACKMOUSEEVENT tracking = { sizeof(tracking), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tracking);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        const auto button = msg == WM_LBUTTONUP ? VolumeClick::Raise : VolumeClick::Lower;
        if (input.button != button || GetCapture() != hwnd) return 0;
        const POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        if (PtInRect(&bounds, point)) {
            SetFluentVolumePosition(hwnd, position() + (button == VolumeClick::Lower ? -kFluentVolumeStep : kFluentVolumeStep));
        }
        input.button = VolumeClick::None;
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        input.wheelRemainder += GET_WHEEL_DELTA_WPARAM(wParam);
        const int steps = input.wheelRemainder / WHEEL_DELTA;
        input.wheelRemainder %= WHEEL_DELTA;
        if (steps != 0) SetFluentVolumePosition(hwnd, position() + steps * kFluentVolumeStep);
        return 0;
    }
    case WM_MOUSELEAVE:
        input.hot = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case WM_CANCELMODE:
        if (GetCapture() == hwnd) ReleaseCapture();
        break;
    case WM_CAPTURECHANGED:
        input.button = VolumeClick::None;
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case WM_CONTEXTMENU:
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_UPDATEUISTATE:
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case WM_NCDESTROY:
        input = {};
        RemoveWindowSubclass(hwnd, FluentVolumeSubclassProc, subclassId);
        break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

static void DrawFluentVolume(HWND hwnd, HDC target)
{
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    if (width <= 0 || height <= 0) return;

    const HDC buffer = CreateCompatibleDC(target);
    const HBITMAP bitmap = buffer ? CreateCompatibleBitmap(target, width, height) : nullptr;
    const HGDIOBJ oldBitmap = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    const bool buffered = oldBitmap && oldBitmap != HGDI_ERROR;
    const HDC dc = buffered ? buffer : target;
    FillFluentRect(dc, bounds, g_fluent.paper);

    const int position = static_cast<int>(SendMessageW(hwnd, TBM_GETPOS, 0, 0));
    const bool focused = GetFocus() == hwnd && !(SendMessageW(hwnd, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
    const bool active = focused || g_fluentVolumeInput.hot || g_fluentVolumeInput.button != VolumeClick::None;
    const float diameter = static_cast<float>((std::min)(width, height) - FluentPx(10));
    if (g_fluentGdiToken && position > 0 && diameter > 0.0f) {
        const bool dark = g_fluent.paper == RGB(28,33,37);
        const COLORREF color = g_fluent.highContrast ? g_fluent.accent :
            dark ? (active ? RGB(126,233,218) : RGB(96,211,197)) :
                   (active ? RGB(10,112,107) : RGB(23,145,139));
        Gdiplus::Graphics graphics(dc);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        Gdiplus::Pen pen(Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color)),
            3.6f * g_fluentDpi / 96.0f);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        graphics.DrawArc(&pen, Gdiplus::RectF((width - diameter) / 2.0f, (height - diameter) / 2.0f,
            diameter, diameter), 135.0f, 270.0f * position / 100.0f);
    }

    const auto value = std::to_wstring(position);
    DrawFluentText(dc, bounds, value.c_str(), g_hFluentVolumeFont, g_fluent.subtle, DT_CENTER);

    if (buffered) {
        BitBlt(target, 0, 0, width, height, buffer, 0, 0, SRCCOPY);
        SelectObject(buffer, oldBitmap);
    }
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
}

static LRESULT CALLBACK FluentTransportSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEMOVE && !GetPropW(hwnd, L"FluentHot")) {
        SetPropW(hwnd, L"FluentHot", reinterpret_cast<HANDLE>(static_cast<INT_PTR>(1)));
        TRACKMOUSEEVENT tracking = { sizeof(tracking), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tracking);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (msg == WM_MOUSELEAVE || msg == WM_SHOWWINDOW) {
        if (RemovePropW(hwnd, L"FluentHot")) InvalidateRect(hwnd, nullptr, FALSE);
    }
    else if (msg == WM_NCDESTROY) {
        RemovePropW(hwnd, L"FluentHot");
        RemoveWindowSubclass(hwnd, FluentTransportSubclassProc, subclassId);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

static bool DrawFluentTransportButton(const DRAWITEMSTRUCT* item)
{
    const bool primary = item->CtlID == IDC_BUTTON_PP;
    const bool browseButton = item->CtlID == IDC_FOLDER_ADD || item->CtlID == IDC_FOLDER_BACK ||
        item->CtlID == IDC_FOLDER_REFRESH || item->CtlID == IDC_PLAYLIST_ADD ||
        item->CtlID == IDC_PLAYLIST_BACK || item->CtlID == IDC_PLAYLIST_REFRESH;
    const bool recording = item->CtlID == IDC_BUTTON_REC && g_rec_semafor.load();
    const wchar_t* glyph = nullptr;
    switch (item->CtlID) {
    case IDC_BUTTON_PP: glyph = IsCompactModePlaybackRunning() ? L"\uE769" : L"\uE768"; break;
    case IDC_PLAYLIST_ADD:
    case IDC_FOLDER_ADD: glyph = L"\uE710"; break;
    case IDC_PLAYLIST_BACK:
    case IDC_FOLDER_BACK: glyph = L"\uE72B"; break;
    case IDC_PLAYLIST_REFRESH:
    case IDC_FOLDER_REFRESH: glyph = L"\uE72C"; break;
    case IDC_BUTTON_REV: glyph = L"\uE892"; break;
    case IDC_BUTTON_FORV: glyph = L"\uE893"; break;
    case IDC_BUTTON_PREVIOUS_STATION: glyph = L"\uE7A7"; break;
    case IDC_BUTTON_EQ: glyph = L"\uE9E9"; break;
    case IDC_ST_SETTING: glyph = L"\uE713"; break;
    case IDC_BUTTON_REC: glyph = recording ? L"\uEA3B" : L"\uEA3F"; break;
    default: return false;
    }

    const RECT target = item->rcItem;
    const int width = target.right - target.left;
    const int height = target.bottom - target.top;
    if (width <= 0 || height <= 0) return true;

    const HDC buffer = CreateCompatibleDC(item->hDC);
    const HBITMAP bitmap = buffer ? CreateCompatibleBitmap(item->hDC, width, height) : nullptr;
    const HGDIOBJ previous = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    const bool buffered = previous && previous != HGDI_ERROR;
    const HDC dc = buffered ? buffer : item->hDC;
    const RECT rc = buffered ? RECT{ 0, 0, width, height } : target;
    const bool pressed = (item->itemState & ODS_SELECTED) != 0;
    const bool hot = GetPropW(item->hwndItem, L"FluentHot") != nullptr;
    const auto highlight = GetFluentHighlight(hot, pressed);
    FillFluentRect(dc, rc, browseButton ? g_fluent.panel : g_fluent.paper);
    const bool alwaysHighlighted = primary || browseButton;
    const bool browsePressed = browseButton && pressed;
    if (alwaysHighlighted || pressed || hot) {
        const COLORREF fill = browsePressed ? g_fluent.accent :
            alwaysHighlighted ? highlight.fill : g_fluent.selected;
        FillFluentShape(dc, rc, fill, browseButton ? FluentPx(kFluentBrowseControlRadius) : FluentLargePx(5));
    }
    const COLORREF text = browsePressed ? g_fluent.onAccent : alwaysHighlighted ? highlight.ink :
        recording ? (g_fluent.paper == RGB(28,33,37) ? RGB(255,149,153) : RGB(174,37,44)) : g_fluent.ink;
    DrawUiIcon(dc, rc, *glyph, browseButton ? FluentPx(18) : FluentLargePx(16), text);
    if (kDrawFluentFocusRect && (item->itemState & ODS_FOCUS)) {
        RECT focus = rc;
        InflateRect(&focus, -FluentPx(3), -FluentPx(3));
        DrawFocusRect(dc, &focus);
    }
    if (buffered) {
        BitBlt(item->hDC, target.left, target.top, width, height, buffer, 0, 0, SRCCOPY);
        SelectObject(buffer, previous);
    }
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
    return true;
}

enum class FluentListRowState { Normal, Selected, Accented };

static RECT DrawFluentListRow(HDC dc, HWND list, const RECT& row, FluentListRowState state, bool focused,
    bool striped = false)
{
    FillFluentRect(dc, row, striped ? g_fluent.panel : g_fluent.paper);

    RECT highlight = row;
    InflateRect(&highlight, -FluentPx(3), -FluentPx(2));
    highlight.right -= FluentPx(3);
    if (state != FluentListRowState::Normal) {
        const COLORREF fill = state == FluentListRowState::Selected ? g_fluent.panel : g_fluent.selected;
        FillFluentShape(dc, highlight, fill, FluentPx(4));
    }
    if (focused && GetFocus() == list && !(SendMessageW(list, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) {
        const int y = (row.top + row.bottom - FluentPx(16)) / 2;
        FillFluentRect(dc, { highlight.left, y, highlight.left + FluentPx(2), y + FluentPx(16) }, g_fluent.accent);
    }

    return { row.left + FluentPx(23), row.top, highlight.right - FluentPx(8), row.bottom };
}

static auto& StationThumbnailCache(StationThumbnailKind kind)
{
    switch (kind) {
    case StationThumbnailKind::ConfiguredLogo: return g_stationLogos;
    case StationThumbnailKind::SearchedLogo: return g_stationSearchedLogos;
    default: return g_stationTrackCovers;
    }
}

static void RequestStationThumbnails(HWND list)
{
    const auto& playlist = ViewedStations();
    std::vector<StationThumbnailRequest> requests;
    if (list && IsWindowVisible(list) && !IsIconic(g_hMainWnd)) {
        const int count = (std::min)(ListView_GetItemCount(list), static_cast<int>(playlist.size()));
        const int top = (std::max)(0, ListView_GetTopIndex(list));
        const int page = (std::max)(1, ListView_GetCountPerPage(list));
        const int end = (std::min)(count, top + 2 * page + 1); // Includes a partially visible row.
        const ULONGLONG now = GetTickCount64();
        auto request = [&](const std::wstring& source, StationThumbnailKind kind) {
            if (source.empty()) return;
            const auto& cache = StationThumbnailCache(kind);
            const auto found = cache.find(source);
            if (found != cache.end() && (!found->second.pixels.empty() ||
                !found->second.retryAfter || now < found->second.retryAfter)) return;
            const StationThumbnailRequest job{ source, kind };
            if (std::find(requests.begin(), requests.end(), job) == requests.end()) requests.push_back(job);
        };
        for (int i = top; i < end; ++i) {
            const auto& station = playlist[i];
            const auto logo = g_stationLogos.find(station.logo);
            if (logo != g_stationLogos.end() && !logo->second.pixels.empty()) continue;
            request(station.logo, StationThumbnailKind::ConfiguredLogo);
            request(station.url, StationThumbnailKind::TrackCover);
            request(station.url, StationThumbnailKind::SearchedLogo);
        }
    }
    if (requests != g_visibleThumbnailRequests) {
        SetStationThumbnailRequests(requests);
        g_visibleThumbnailRequests = std::move(requests);
    }
}

static const std::vector<uint32_t>* StationThumbnailPixels(const std::wstring& source, StationThumbnailKind kind)
{
    const auto& cache = StationThumbnailCache(kind);
    const auto found = cache.find(source);
    return found == cache.end() || found->second.pixels.empty() ? nullptr : &found->second.pixels;
}

static bool DrawThumbnailPixels(HDC dc, const RECT& bounds, const std::vector<uint32_t>& pixels, int size)
{
    if (!g_fluentGdiToken || pixels.size() != static_cast<size_t>(size) * size) return false;
    Gdiplus::Bitmap image(size, size, size * sizeof(uint32_t), PixelFormat32bppARGB,
        reinterpret_cast<BYTE*>(const_cast<uint32_t*>(pixels.data())));
    Gdiplus::Graphics graphics(dc);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::ImageAttributes attributes;
    attributes.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    const Gdiplus::Rect destination(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
    return graphics.DrawImage(&image, destination, 0, 0, size, size, Gdiplus::UnitPixel, &attributes) == Gdiplus::Ok;
}

static void DrawStationThumbnail(HDC dc, const RECT& bounds, const PlaylistItem& station)
{
    FillFluentShape(dc, bounds, g_fluent.panel, FluentPx(4));
    if (g_fluentGdiToken) {
        const auto* pixels = StationThumbnailPixels(station.logo, StationThumbnailKind::ConfiguredLogo);
        if (!pixels && !station.url.empty()) {
            const auto* searchedLogo = StationThumbnailPixels(station.url, StationThumbnailKind::SearchedLogo);
            const auto generation = g_playbackGeneration.load();
            const bool awaitingTrack = g_stationArtworkGeneration == generation &&
                g_trackMetadataGeneration != generation &&
                SameLocalPath(g_activeRadio.playlistPath, g_openStationPlaylist) && station.url == g_activeRadio.url;
            if (awaitingTrack) pixels = searchedLogo;
            if (!pixels) pixels = StationThumbnailPixels(station.url, StationThumbnailKind::TrackCover);
            if (!pixels) pixels = searchedLogo;
        }
        if (pixels && DrawThumbnailPixels(dc, bounds, *pixels, kStationThumbnailSize)) return;
    }
    DrawUiIcon(dc, bounds, kTrackThumbnailPlaceholderGlyph[0], FluentLargePx(16), g_fluent.subtle);
}

static void DrawFluentStationRow(HDC dc, const RECT& row, const PlaylistItem& station)
{
    const int size = (std::min)(FluentPx(kFluentMediaThumbnailSize),
        (std::max)(1, static_cast<int>(row.bottom - row.top) - FluentPx(4)));
    const int left = row.left + FluentPx(9);
    const int middle = (row.top + row.bottom) / 2;
    const int top = middle - size / 2;
    DrawStationThumbnail(dc, { left, top, left + size, top + size }, station);

    const wchar_t* name = station.name.empty() || station.name == station.url ?
        Tr("main.unnamed_station", L"Станция без названия") : station.name.c_str();
    const int textLeft = left + size + FluentPx(8);
    const int textRight = row.right - FluentPx(12);
    const auto& track = station.lastTrack;
    if (track.title.empty() && track.artist.empty()) {
        DrawFluentText(dc, { textLeft, row.top, textRight, row.bottom }, name,
            g_hFluentListHeadingFont, g_fluent.ink);
        return;
    }

    const int lineHeight = FluentPx(17);
    const int textTop = middle - (3 * lineHeight) / 2;
    DrawFluentText(dc, { textLeft, textTop, textRight, textTop + lineHeight },
        track.title.c_str(), g_hFluentListHeadingFont, g_fluent.ink);
    DrawFluentText(dc, { textLeft, textTop + lineHeight, textRight, textTop + 2 * lineHeight },
        track.artist.c_str(), hListboxFont, g_fluent.ink);
    DrawFluentText(dc, { textLeft, textTop + 2 * lineHeight, textRight, textTop + 3 * lineHeight },
        name, g_hFluentStationNameFont, g_fluent.subtle);
}

static void PaintFluentStationList(HWND list, HDC dc, const RECT& client, const RECT& damage)
{
    FillFluentRect(dc, damage, g_fluent.paper);
    const auto* entry = FindRadioPlaylist(g_openStationPlaylist);
    const auto& playlist = ViewedStations();
    if (playlist.empty()) {
        const wchar_t* text = entry && entry->loading ? Tr("folders.loading", L"Загрузка...") :
            entry && entry->unavailable ? Tr("playlists.unavailable", L"Плейлист недоступен") :
            Tr("playlists.no_stations", L"В плейлисте нет радиостанций");
        DrawFluentText(dc, client, text, hListboxFont, g_fluent.subtle, DT_CENTER);
        return;
    }
    const int playingRow = g_localMode ? -1 : ViewedPlayingRow();
    const int count = (std::min)(ListView_GetItemCount(list), static_cast<int>(playlist.size()));
    for (int i = (std::max)(0, ListView_GetTopIndex(list)); i < count; ++i) {
        RECT row = {};
        if (!ListView_GetItemRect(list, i, &row, LVIR_BOUNDS) || row.top >= damage.bottom) break;
        if (row.bottom <= damage.top) continue;
        row.left = client.left;
        row.right = client.right;
        const UINT state = ListView_GetItemState(list, i, LVIS_SELECTED | LVIS_FOCUSED);
        const auto rowState = i == playingRow ? FluentListRowState::Accented :
            (state & LVIS_SELECTED) ? FluentListRowState::Selected : FluentListRowState::Normal;
        DrawFluentListRow(dc, list, row, rowState, (state & LVIS_FOCUSED) != 0, (i & 1) != 0);
        DrawFluentStationRow(dc, row, playlist[i]);
    }
}

static void PaintFluentPlaylistCatalog(HWND list, HDC dc, const RECT& client, const RECT& damage)
{
    FillFluentRect(dc, damage, g_fluent.paper);
    if (g_stationPlaylistPaths.empty()) {
        DrawFluentText(dc, client, Tr("playlists.empty", L"Нет добавленных плейлистов"),
            hListboxFont, g_fluent.subtle, DT_CENTER);
        return;
    }
    const int count = (std::min)(ListView_GetItemCount(list), static_cast<int>(g_stationPlaylistPaths.size()));
    for (int i = (std::max)(0, ListView_GetTopIndex(list)); i < count; ++i) {
        RECT row{};
        if (!ListView_GetItemRect(list, i, &row, LVIR_BOUNDS) || row.top >= damage.bottom) break;
        if (row.bottom <= damage.top) continue;
        row.left = client.left;
        row.right = client.right;
        const UINT state = ListView_GetItemState(list, i, LVIS_SELECTED | LVIS_FOCUSED);
        DrawFluentListRow(dc, list, row, (state & LVIS_SELECTED) ? FluentListRowState::Selected :
            FluentListRowState::Normal, (state & LVIS_FOCUSED) != 0, (i & 1) != 0);
        const auto& path = g_stationPlaylistPaths[i];
        const auto name = std::filesystem::path(path).filename().wstring();
        const int size = FluentPx(kFluentCatalogTileSize);
        const int middle = (row.top + row.bottom) / 2;
        const int left = row.left + FluentPx(9);
        const RECT art = { left, middle - size / 2, left + size, middle - size / 2 + size };
        FillFluentShape(dc, art, g_fluent.panel, FluentPx(kFluentMediaCornerRadius));
        DrawUiIcon(dc, art, L'\uE8FD', FluentLargePx(16), g_fluent.accent);
        const int line = FluentPx(17);
        DrawFluentText(dc, { art.right + FluentPx(8), middle - line, row.right - FluentPx(12), middle },
            name.c_str(), g_hFluentListHeadingFont, g_fluent.ink);
        const auto* entry = FindRadioPlaylist(path);
        const wchar_t* detail = entry && entry->unavailable ? Tr("playlists.unavailable", L"Плейлист недоступен") :
            path.c_str();
        DrawFluentText(dc, { art.right + FluentPx(8), middle, row.right - FluentPx(12), middle + line },
            detail, g_hFluentStationNameFont, g_fluent.subtle);
    }
}

static void PaintFluentHistory(HWND list, HDC dc, const RECT& client, const RECT& damage)
{
    FillFluentRect(dc, damage, g_fluent.paper);
    const int count = (std::min)(ListBox_GetCount(list), static_cast<int>(g_fluentHistory.size()));
    const int selected = ListBox_GetCurSel(list);
    const int focused = GetFocus() == list && !(SendMessageW(list, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)
        ? ListBox_GetCaretIndex(list) : LB_ERR;

    for (int i = (std::max)(0, ListBox_GetTopIndex(list)); i < count; ++i) {
        RECT row = {};
        if (ListBox_GetItemRect(list, i, &row) == LB_ERR || row.top >= damage.bottom) break;
        if (row.bottom <= damage.top) continue;
        row.left = client.left;
        row.right = client.right;
        const auto state = i == selected ? FluentListRowState::Accented :
            i == focused ? FluentListRowState::Selected : FluentListRowState::Normal;
        RECT text = DrawFluentListRow(dc, list, row, state, false);
        const auto& entry = g_fluentHistory[i];
        RECT time = text;
        time.left = row.left + FluentPx(8);
        time.right = (std::min)(text.right, time.left + FluentLargePx(36));
        DrawFluentText(dc, time, entry.time, g_hFluentHistoryTimeFont, g_fluent.subtle);
        text.left = time.right + FluentPx(8);
        DrawFluentText(dc, text, entry.title.c_str(), hListboxFont, g_fluent.ink);
    }
}

static void InvalidateLocalTrackRow(HWND hDlg, const std::wstring* path)
{
    if (!path) return;
    const auto row = g_localRowByPath.find(*path);
    if (row != g_localRowByPath.end()) {
        InvalidateStationRow(GetDlgItem(hDlg, IDC_FOLDER_LIST), static_cast<int>(row->second));
    }
}

static void ReportMissingLocalTrack(HWND hDlg, std::wstring path)
{
    // Keep a missing current entry only as the anchor for Previous and Next.
    const auto queued = std::find(g_localQueue->files.begin(), g_localQueue->files.end(), path);
    if (queued != g_localQueue->files.end()) {
        const auto index = queued - g_localQueue->files.begin();
        if (index != g_localQueue->index) {
            if (index < g_localQueue->index) --g_localQueue->index;
            g_localQueue->files.erase(queued);
        }
    }

    if (const auto found = g_localRowByPath.find(path); found != g_localRowByPath.end()) {
        RemoveLocalLoudnessTrack(path);
        const size_t index = found->second;
        const int row = static_cast<int>(index);
        const HWND list = GetDlgItem(hDlg, IDC_FOLDER_LIST);
        const int selected = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        const int focused = ListView_GetNextItem(list, -1, LVNI_FOCUSED);
        const int mark = ListView_GetSelectionMark(list);
        if (selected >= row) ListView_SetItemState(list, selected, 0, LVIS_SELECTED);
        if (focused >= row) ListView_SetItemState(list, focused, 0, LVIS_FOCUSED);

        g_localRows.erase(g_localRows.begin() + index);
        g_localRowByPath.erase(found);
        for (auto& entry : g_localRowByPath) {
            if (entry.second > index) --entry.second;
        }
        g_localThumbnailOrder.erase(std::remove(g_localThumbnailOrder.begin(), g_localThumbnailOrder.end(), index),
            g_localThumbnailOrder.end());
        for (auto& thumbnailRow : g_localThumbnailOrder) {
            if (thumbnailRow > index) --thumbnailRow;
        }
        g_localProbeTop = -1;
        ListView_SetItemCountEx(list, static_cast<int>(g_localRows.size()), LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
        if (selected > row) ListView_SetItemState(list, selected - 1, LVIS_SELECTED, LVIS_SELECTED);
        if (focused > row) ListView_SetItemState(list, focused - 1, LVIS_FOCUSED, LVIS_FOCUSED);
        if (mark >= row) ListView_SetSelectionMark(list, mark == row ? -1 : mark - 1);
        InvalidateRect(list, nullptr, FALSE);
        SyncLocalSeek(hDlg);
    }

    g_missingLocalTrackName = std::filesystem::path(path).filename().wstring();
    SetTimer(hDlg, kMissingLocalTrackTimer, kMissingLocalTrackNoticeMs, nullptr);
    InvalidateNowPlayingBar(hDlg, false);
}

static bool CheckLocalTrackAvailable(HWND hDlg, const std::wstring& path)
{
    if (!IsLocalTrackMissing(path)) return true;
    ReportMissingLocalTrack(hDlg, path);
    return false;
}

static void UpdateLocalLoudnessPriority(HWND hDlg, bool queueFirst = false)
{
    if (!g_enableLocalPreGain) return;
    std::vector<std::wstring> priority;
    const auto add = [&](const std::wstring& path) {
        if (std::find(priority.begin(), priority.end(), path) == priority.end()) priority.push_back(path);
    };
    if (!queueFirst) {
        const int row = ListView_GetNextItem(GetDlgItem(hDlg, IDC_FOLDER_LIST), -1, LVNI_SELECTED);
        if (row >= 0 && static_cast<size_t>(row) < g_localRows.size() && !g_localRows[row].isFolder) {
            add(g_localRows[row].path);
            if (static_cast<size_t>(row) + 1 < g_localRows.size()) add(g_localRows[row + 1].path);
        }
    }
    if (g_localMode && !g_localQueue->removed) {
        if (const auto* path = g_localQueue->Current()) add(*path);
        if (g_localQueue->CanStep(1)) add(g_localQueue->files[g_localQueue->index + 1]);
    }
    PrioritizeLocalLoudness(std::move(priority));
}

static void StartQueuedLocalTrack(HWND hDlg, bool afterEof, int64_t startMs = 0)
{
    const auto* path = g_localQueue->Current();
    if (!path || g_localQueue->removed) return;
    g_restoredLocalCoverLabels.reset();
    const bool fromRadio = !g_localMode;
    if (fromRadio) {
        StopRecording();
        EnableWindow(GetDlgItem(hDlg, IDC_BUTTON_REC), FALSE);
    }
    g_localMode = g_localInProgress = g_localAutoAdvance = true;
    g_localAdvanceOnError = afterEof;
    g_localPositionMs = startMs;
    g_localElapsedSeconds = static_cast<int>(startMs / 1000);
    g_localTrackInfoReady = false;
    g_localTrackPreGain = g_enableLocalPreGain ? std::make_shared<LocalTrackPreGain>() : nullptr;
    g_localPreGainDb.reset();
    g_localNowPlaying = {};
    g_localNowPlaying.title = std::filesystem::path(*path).stem().wstring();
    g_nowPlayingStatus = TrString("folders.opening", L"Открытие файла...");
    g_nowPlayingTitle.clear();
    g_limiterRiderStatus.clear();
    g_lufsNormalizerStatus.clear();
    g_displayedStationArtworkUrl.clear();
    InvalidateStationRow(GetDlgItem(hDlg, IDC_LIST_URL), ViewedPlayingRow());
    InvalidateLocalTrackRow(hDlg, path);
    if (fromRadio) SetupMainDialogTooltips(hDlg);
    UpdateLocalPlaybackEffects();
    UpdateLocalLoudnessPriority(hDlg, true);
    g_localGeneration = QueuePlaybackRequest({ PlaybackRequestKind::Local, 0, {}, *path, startMs,
        false, g_localTrackPreGain });
    SyncLocalSeek(hDlg);
    UpdatePlayPauseButtonIcon(hDlg);
    InvalidateNowPlayingBar(hDlg);
}

static bool StartLocalRow(HWND hDlg, int row, int64_t startMs = 0)
{
    if (g_openLocalFolder.empty() || row < 0 || static_cast<size_t>(row) >= g_localRows.size() ||
        g_localRows[row].isFolder) return false;
    if (!CheckLocalTrackAvailable(hDlg, g_localRows[row].path)) return false;
    InvalidateLocalTrackRow(hDlg, g_localQueue->Current());
    if (g_localQueue->removed || !SameLocalPath(g_localQueue->folder, g_openLocalFolder) ||
        !SameLocalPath(g_localQueue->rootFolder, g_localFolderSelection)) {
        g_localQueue = std::make_shared<LocalTrackQueue>();
    }
    g_localQueue->files.clear();
    g_localQueue->rootFolder = g_localFolderSelection;
    g_localQueue->folder = g_openLocalFolder;
    for (size_t i = 0; i < g_localRows.size(); ++i) {
        const auto& entry = g_localRows[i];
        if (entry.isFolder) continue;
        if (i == static_cast<size_t>(row)) g_localQueue->index = static_cast<int>(g_localQueue->files.size());
        g_localQueue->files.push_back(entry.path);
    }
    StartQueuedLocalTrack(hDlg, false, startMs);
    return true;
}

static void ResumeQueuedLocalTrack(HWND hDlg)
{
    const auto* path = g_localQueue->Current();
    if (path && !g_localQueue->removed && CheckLocalTrackAvailable(hDlg, *path)) {
        StartQueuedLocalTrack(hDlg, false);
    }
}

static struct {
    std::wstring path;
    LocalWaveform waveform;
    int64_t duration = 0;
    int hoverX = -1;
    bool syncPending = false;
} g_localSeek;

static void SyncLocalSeek(HWND hDlg)
{
    const HWND seek = GetDlgItem(hDlg, IDC_LOCAL_SEEK);
    if (!seek || CompactModeIsActive() || !(GetWindowLongPtrW(seek, GWL_STYLE) & WS_VISIBLE)) return;
    const int row = ListView_GetNextItem(GetDlgItem(hDlg, IDC_FOLDER_LIST), -1, LVNI_SELECTED);
    const auto* playing = g_localInProgress ? g_localQueue->Current() : nullptr;
    const std::wstring* path = playing;
    int64_t duration = playing ? g_localNowPlaying.durationMs : 0;
    if (!playing && !g_openLocalFolder.empty() && row >= 0 &&
        static_cast<size_t>(row) < g_localRows.size() && !g_localRows[row].isFolder) {
        path = &g_localRows[row].path;
        duration = g_localRows[row].info.durationMs;
    }
    if (playing && !duration) {
        const auto found = g_localRowByPath.find(*playing);
        if (found != g_localRowByPath.end()) duration = g_localRows[found->second].info.durationMs;
    }
    const auto wanted = path ? *path : std::wstring{};
    if (!SameLocalPath(wanted, g_localSeek.path)) {
        g_localSeek.path = wanted;
        g_localSeek.waveform = {};
        g_localSeek.hoverX = -1;
        RequestLocalWaveform(hDlg, wanted);
    }
    g_localSeek.duration = g_localSeek.waveform.durationMs > 0 ? g_localSeek.waveform.durationMs : duration;
    const bool enabled = g_localSeek.duration > 0;
    if (enabled != (IsWindowEnabled(seek) != FALSE)) {
        if (!enabled && GetFocus() == seek) SetFocus(GetDlgItem(hDlg, IDC_FOLDER_LIST));
        EnableWindow(seek, enabled);
    }
    InvalidateRect(seek, nullptr, FALSE);
}

static int64_t LocalSeekTimeAt(const RECT& wave, int x)
{
    const int span = wave.right - wave.left;
    return span > 0 ? av_rescale(g_localSeek.duration,
        std::clamp(x - static_cast<int>(wave.left), 0, span), span) : 0;
}

static void SeekLocalTrack(HWND hDlg, int64_t time)
{
    const auto duration = g_localSeek.duration;
    if (duration <= 0) return;
    // Keep an audible tail so clicking the far edge isn't a disguised Next command.
    const int64_t target = std::clamp(time, int64_t{}, duration - (std::min)(duration, int64_t{ 100 }));
    if (g_localInProgress) {
        const auto* path = g_localQueue->Current();
        if (!path || !SameLocalPath(*path, g_localSeek.path)) return;
        if (!CheckLocalTrackAvailable(hDlg, *path)) return;
        g_localAdvanceOnError = false;
        g_localPositionMs = target;
        g_localElapsedSeconds = static_cast<int>(target / 1000);
        g_localGeneration = QueuePlaybackRequest({ PlaybackRequestKind::Local, 0, {}, *path, target,
            g_localTrackInfoReady, g_localTrackPreGain });
        InvalidateNowPlayingBar(hDlg, false);
        InvalidateRect(GetDlgItem(hDlg, IDC_LOCAL_SEEK), nullptr, FALSE);
    }
    else {
        const int row = ListView_GetNextItem(GetDlgItem(hDlg, IDC_FOLDER_LIST), -1, LVNI_SELECTED);
        if (row >= 0 && static_cast<size_t>(row) < g_localRows.size() &&
            SameLocalPath(g_localRows[row].path, g_localSeek.path)) StartLocalRow(hDlg, row, target);
    }
}

static LRESULT CALLBACK LocalSeekProc(HWND seek, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    const HWND dialog = GetParent(seek);
    RECT area{};
    GetClientRect(seek, &area);
    const int inset = (std::min)(FluentPx(8), static_cast<int>(area.right) / 4);
    const int topPadding = (std::max)(0, static_cast<int>(area.bottom) - FluentPx(kFluentLocalSeekHeight));
    const RECT wave{ inset, topPadding + FluentPx(2), area.right - inset, area.bottom - FluentPx(4) };
    const int width = wave.right - wave.left;
    const int height = wave.bottom - wave.top;
    const int64_t duration = g_localSeek.duration;
    const auto position = std::clamp(g_localInProgress ? g_localPositionMs : int64_t{}, int64_t{}, duration);
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        const HDC windowDc = BeginPaint(seek, &ps);
        const HDC dc = CreateCompatibleDC(windowDc);
        const HBITMAP buffer = dc && area.right > 0 && area.bottom > 0
            ? CreateCompatibleBitmap(windowDc, area.right, area.bottom) : nullptr;
        const HDC target = buffer ? dc : windowDc;
        const auto oldBitmap = buffer ? SelectObject(dc, buffer) : nullptr;
        FillFluentRect(target, area, g_fluent.paper);
        if (width > 0 && height > 0) {
            const int played = duration ? static_cast<int>(av_rescale(position, width, duration)) : 0;
            const bool light = !g_fluent.highContrast && g_fluent.paper == RGB(250,251,252);
            const COLORREF playedColor = light ? RGB(120,165,169) : g_fluent.accent;
            const COLORREF hoverColor = light ? playedColor : g_fluent.ink;
            const auto& peaks = g_localSeek.waveform.peaks;
            if (peaks.empty()) {
                const int y = wave.bottom - (std::min)(FluentPx(2), height);
                FillFluentRect(target, { wave.left, y, wave.right, wave.bottom }, g_fluent.line);
                if (played > 0) {
                    FillFluentRect(target, { wave.left, y, wave.left + played, wave.bottom }, playedColor);
                }
            }
            else {
                const int gap = FluentPx(2);
                const int count = (std::min)((width + gap) / (gap + 1),
                    2 * (std::max)(1, (width + FluentPx(5)) / FluentPx(10)));
                const int minBarHeight = (std::min)(FluentPx(3), height);
                const auto pending = g_fluent.highContrast ? g_fluent.subtle :
                    light ? RGB(189,203,205) : MixFluentColors(g_fluent.accent, g_fluent.paper, 52);
                for (int i = 0; i < count; ++i) {
                    const size_t first = static_cast<size_t>(i) * peaks.size() / count;
                    const size_t end = (std::max)(first + 1,
                        static_cast<size_t>(i + 1) * peaks.size() / count);
                    // Average the cached peaks in each column so a single loud sample won't flatten the shape.
                    const int sum = std::accumulate(peaks.begin() + first, peaks.begin() + end, 0);
                    const int top = wave.bottom - minBarHeight -
                        MulDiv(sum, height - minBarHeight, static_cast<int>((end - first) * 255));
                    const int left = (width + gap) * i / count;
                    const int right = (width + gap) * (i + 1) / count - gap;
                    const int split = std::clamp(played, left, right);
                    if (split > left) {
                        FillFluentRect(target, { wave.left + left, top, wave.left + split, wave.bottom }, playedColor);
                    }
                    if (split < right) {
                        FillFluentRect(target, { wave.left + split, top, wave.left + right, wave.bottom }, pending);
                    }
                }
            }
            if (duration > 0) {
                if (g_localInProgress) {
                    const int x = wave.left + (std::min)(played, width - 1);
                    FillFluentRect(target, { x, wave.top, x + 1, wave.bottom }, playedColor);
                }
                const int hover = g_localSeek.hoverX;
                if (hover >= wave.left && hover < wave.right) {
                    FillFluentRect(target, { hover, wave.top, hover + 1, wave.bottom }, hoverColor);
                }
            }
        }
        if (buffer) {
            BitBlt(windowDc, 0, 0, area.right, area.bottom, dc, 0, 0, SRCCOPY);
            SelectObject(dc, oldBitmap);
            DeleteObject(buffer);
        }
        if (dc) DeleteDC(dc);
        EndPaint(seek, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (duration > 0 && width > 0) {
            const int x = std::clamp(GET_X_LPARAM(lParam), static_cast<int>(wave.left),
                static_cast<int>(wave.right) - 1);
            if (g_localSeek.hoverX < 0) {
                TRACKMOUSEEVENT tracking{ sizeof(tracking), TME_LEAVE, seek, 0 };
                TrackMouseEvent(&tracking);
            }
            if (g_localSeek.hoverX != x) {
                g_localSeek.hoverX = x;
                InvalidateRect(seek, nullptr, FALSE);
            }
        }
        return 0;
    case WM_MOUSELEAVE:
        g_localSeek.hoverX = -1;
        InvalidateRect(seek, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        if (duration > 0 && LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (duration > 0) {
            SetFocus(seek);
            SetCapture(seek);
        }
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == seek) {
            ReleaseCapture();
            const POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            if (duration > 0 && width > 0 && PtInRect(&area, point)) SeekLocalTrack(dialog, LocalSeekTimeAt(wave, point.x));
        }
        return 0;
    case WM_CANCELMODE:
        if (GetCapture() == seek) ReleaseCapture();
        break;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_KEYDOWN:
        if (duration > 0 && !(lParam & (1L << 30))) {
            switch (wParam) {
            case VK_LEFT: SeekLocalTrack(dialog, position - 5000); return 0;
            case VK_RIGHT: SeekLocalTrack(dialog, position + 5000); return 0;
            case VK_HOME: SeekLocalTrack(dialog, 0); return 0;
            case VK_END: SeekLocalTrack(dialog, duration); return 0;
            }
        }
        break;
    case WM_SHOWWINDOW:
        if (!wParam && !g_localSeek.path.empty()) {
            g_localSeek.path.clear();
            g_localSeek.waveform = {};
            g_localSeek.duration = 0;
            g_localSeek.hoverX = -1;
            RequestLocalWaveform(dialog, {});
        }
        break;
    case WM_NCDESTROY:
        RemoveWindowSubclass(seek, LocalSeekProc, subclassId);
        break;
    }
    return DefSubclassProc(seek, message, wParam, lParam);
}

static void SelectLocalBrowseRow(HWND list, int row)
{
    ListView_SetItemState(list, row, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    ListView_SetSelectionMark(list, row);
    ListView_EnsureVisible(list, row, FALSE);
}

static void SelectQueuedLocalTrack(HWND hDlg)
{
    const auto* path = g_localQueue->Current();
    if (!path) return;
    if (g_localFolderLoading && SameLocalPath(g_openLocalFolder, g_localQueue->folder)) {
        g_localPathToSelect = *path;
        return;
    }
    const auto row = g_localRowByPath.find(*path);
    if (row == g_localRowByPath.end()) return;

    const HWND list = GetDlgItem(hDlg, IDC_FOLDER_LIST);
    const int next = static_cast<int>(row->second);
    const int previous = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    if (previous >= 0 && previous != next) {
        ListView_SetItemState(list, previous, 0, LVIS_FOCUSED | LVIS_SELECTED);
        InvalidateStationRow(list, previous);
    }
    SelectLocalBrowseRow(list, next);
}

static bool StepLocalTrack(HWND hDlg, int direction, bool afterEof = false)
{
    while (g_localQueue->CanStep(direction)) {
        if (CheckLocalTrackAvailable(hDlg, g_localQueue->files[g_localQueue->index + direction])) break;
    }
    if (!g_localQueue->CanStep(direction)) return false;
    InvalidateLocalTrackRow(hDlg, g_localQueue->Current());
    g_localQueue->index += direction;
    StartQueuedLocalTrack(hDlg, afterEof);
    SelectQueuedLocalTrack(hDlg);
    return true;
}

static void StepBrowsedLocalTrack(HWND hDlg, int direction)
{
    if (g_openLocalFolder.empty() || g_localFolderLoading) return;
    const int selected = ListView_GetNextItem(GetDlgItem(hDlg, IDC_FOLDER_LIST), -1, LVNI_SELECTED);
    if (selected < 0 || static_cast<size_t>(selected) >= g_localRows.size() || g_localRows[selected].isFolder) return;
    for (int row = selected + direction; row >= 0 && static_cast<size_t>(row) < g_localRows.size();) {
        const auto count = g_localRows.size();
        if (!g_localRows[row].isFolder && StartLocalRow(hDlg, row)) {
            SelectQueuedLocalTrack(hDlg);
            return;
        }
        // A missing file is removed, so the next row may now occupy the same index.
        if (direction < 0 || g_localRows.size() == count) row += direction;
    }
}

static const std::wstring* FindLocalFolderRoot(const std::wstring& folder)
{
    for (std::filesystem::path path(folder); !path.empty();) {
        const auto root = std::find_if(g_localFolders.begin(), g_localFolders.end(),
            [&](const auto& added) { return SameLocalPath(added, path.native()); });
        if (root != g_localFolders.end()) return &*root;
        const auto parent = path.parent_path();
        if (parent == path) break;
        path = parent;
    }
    return nullptr;
}

static void SetLocalFolderView(HWND hDlg, std::wstring folder, std::wstring pathToSelect = {},
    bool restoring = false)
{
    g_localFolderRestore = restoring ? LocalFolderRestore::Loading : LocalFolderRestore::Done;
    g_openLocalFolder = std::move(folder);
    g_localPathToSelect = std::move(pathToSelect);
    g_localRows.clear();
    g_localRowByPath.clear();
    g_localThumbnailOrder.clear();
    g_localProbeTop = -1;
    g_localFolderLoading = !g_openLocalFolder.empty();
    g_localFolderRefreshing = false;
    RequestLocalFolderScan(hDlg, ++g_localFolderRevision, g_openLocalFolder,
        restoring ? g_localFolderSelection : std::wstring{},
        restoring && g_playbackGeneration.load() == 0 ? g_localPathToSelect : std::wstring{});
    const HWND list = GetDlgItem(hDlg, IDC_FOLDER_LIST);
    ListView_SetItemState(list, -1, 0, LVIS_FOCUSED | LVIS_SELECTED);
    ListView_SetSelectionMark(list, -1);
    const auto rowHeightImages = g_localFolderLoading || !g_hCatalogRowHeightImageList
        ? g_hMediaRowHeightImageList : g_hCatalogRowHeightImageList;
    if (ListView_GetImageList(list, LVSIL_SMALL) != rowHeightImages) {
        ListView_SetImageList(list, rowHeightImages, LVSIL_SMALL);
    }
    ListView_SetItemCount(list, g_localFolderLoading ? 0 : static_cast<int>(g_localFolders.size()));
    LayoutLocalFolderContent(hDlg);
    if (!g_localFolderLoading) {
        for (size_t i = 0; i < g_localFolders.size(); ++i) {
            if (SameLocalPath(g_localFolders[i], g_localFolderSelection)) {
                SelectLocalBrowseRow(list, static_cast<int>(i));
                break;
            }
        }
    }
    ShowSelectedMainList(hDlg);
    UpdateLocalLoudnessPriority(hDlg);
    InvalidateRect(list, nullptr, FALSE);
}

static void ShowMainTabContent(HWND hDlg)
{
    SetupMainDialogTooltips(hDlg);
    if (IsBrowsingLocalFiles(hDlg) && g_localFolderRestore == LocalFolderRestore::Pending) {
        g_localFolderRestore = LocalFolderRestore::Done;
        if (const auto* root = FindLocalFolderRoot(g_restoreLocalFolder)) {
            g_localFolderSelection = *root;
            SetLocalFolderView(hDlg, std::move(g_restoreLocalFolder), std::move(g_restoreLocalTrack), true);
            return;
        }
    }
    ShowSelectedMainList(hDlg);
}

static void ReturnToPlayedLocalTrack(HWND hDlg)
{
    const auto* current = g_localQueue->Current();
    // A request that has not started yet does not replace either played track.
    const auto& target = current && SameLocalPath(*current, g_lastPlayedLocal.path)
        ? g_previousPlayedLocal : g_lastPlayedLocal;
    if (!target.queue || target.queue->removed || !CheckLocalTrackAvailable(hDlg, target.path)) return;

    const auto& files = target.queue->files;
    const auto track = std::find_if(files.begin(), files.end(),
        [&](const auto& path) { return SameLocalPath(path, target.path); });
    if (track == files.end()) return;

    InvalidateLocalTrackRow(hDlg, current);
    g_localQueue = target.queue;
    g_localQueue->index = static_cast<int>(track - files.begin());
    TabCtrl_SetCurSel(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS), 2);
    if (!SameLocalPath(g_openLocalFolder, g_localQueue->folder) ||
        !SameLocalPath(g_localFolderSelection, g_localQueue->rootFolder) ||
        (!g_localFolderLoading && g_localRowByPath.find(*track) == g_localRowByPath.end())) {
        g_localFolderSelection = g_localQueue->rootFolder;
        SetLocalFolderView(hDlg, g_localQueue->folder, *track);
    }
    else ShowSelectedMainList(hDlg);
    StartQueuedLocalTrack(hDlg, false);
    SelectQueuedLocalTrack(hDlg);
}

static void ApplyLocalFolderScan(HWND list, LocalLibraryUpdate& update, bool refreshing)
{
    if (refreshing && !g_localRows.empty() &&
        g_localRows.size() == update.folders.size() + update.files.size() &&
        std::equal(update.folders.begin(), update.folders.end(), g_localRows.begin(),
            [](const auto& path, const auto& row) { return row.isFolder && row.path == path; }) &&
        std::equal(update.files.begin(), update.files.end(), g_localRows.begin() + update.folders.size(),
            [](const auto& path, const auto& row) { return !row.isFolder && row.path == path; })) {
        for (auto& row : g_localRows) row.probed = false;
        g_localProbeTop = -1;
        if (IsWindowVisible(list)) RequestVisibleLocalTracks(list);
        return;
    }

    const int oldTop = refreshing ? (std::max)(0, ListView_GetTopIndex(list)) : 0;
    const int oldSelection = refreshing ? ListView_GetNextItem(list, -1, LVNI_SELECTED) : -1;
    const int oldFocus = refreshing ? ListView_GetNextItem(list, -1, LVNI_FOCUSED) : -1;
    int top = oldTop, selected = -1, focused = -1, targetRow = -1;
    std::vector<LocalBrowseRow> rows;
    std::unordered_map<std::wstring, size_t> byPath;
    std::deque<size_t> thumbnailOrder;
    rows.reserve(update.folders.size() + update.files.size());
    byPath.reserve(update.files.size());
    const auto matches = [](int oldRow, const std::wstring& path) {
        return oldRow >= 0 && static_cast<size_t>(oldRow) < g_localRows.size() &&
            g_localRows[oldRow].path == path;
    };
    const auto append = [&](std::wstring path, bool isFolder) {
        const auto row = static_cast<int>(rows.size());
        if (oldTop > 0 && matches(oldTop, path)) top = row;
        if (matches(oldSelection, path)) selected = row;
        if (matches(oldFocus, path)) focused = row;
        if (!isFolder && !g_localPathToSelect.empty() && SameLocalPath(path, g_localPathToSelect)) {
            targetRow = row;
        }
        auto name = isFolder ? std::filesystem::path(path).filename().wstring() :
            std::filesystem::path(path).stem().wstring();
        LocalTrackInfo info;
        if (!isFolder) {
            byPath.emplace(path, rows.size());
            if (const auto old = g_localRowByPath.find(path); old != g_localRowByPath.end()) {
                // Keep what is already on screen until the background probe rechecks this file.
                info = std::move(g_localRows[old->second].info);
            }
        }
        rows.push_back({ std::move(path), std::move(name), isFolder, std::move(info) });
    };
    for (auto& path : update.folders) append(std::move(path), true);
    for (auto& path : update.files) append(std::move(path), false);
    for (const size_t row : g_localThumbnailOrder) {
        const auto next = byPath.find(g_localRows[row].path);
        if (next != byPath.end() && !rows[next->second].info.thumbnail.empty()) {
            thumbnailOrder.push_back(next->second);
        }
    }

    const bool visible = IsWindowVisible(list) != FALSE;
    if (visible) SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    if (oldSelection >= 0 && oldSelection != selected) ListView_SetItemState(list, oldSelection, 0, LVIS_SELECTED);
    if (oldFocus >= 0 && oldFocus != focused) ListView_SetItemState(list, oldFocus, 0, LVIS_FOCUSED);
    g_localRows = std::move(rows);
    g_localRowByPath = std::move(byPath);
    g_localThumbnailOrder = std::move(thumbnailOrder);
    g_localPathToSelect.clear();
    g_localProbeTop = -1;
    const int count = static_cast<int>(g_localRows.size());
    const int oldCount = ListView_GetItemCount(list);
    if (oldCount != count) {
        ListView_SetItemCountEx(list, count, LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
        if (!oldCount || !count) LayoutLocalFolderContent(GetParent(list));
    }
    if (refreshing) {
        if (selected >= 0 && selected != oldSelection) ListView_SetItemState(list, selected, LVIS_SELECTED, LVIS_SELECTED);
        if (focused >= 0 && focused != oldFocus) ListView_SetItemState(list, focused, LVIS_FOCUSED, LVIS_FOCUSED);
        if (selected != oldSelection) ListView_SetSelectionMark(list, selected);
        if (count > 0) {
            const int page = (std::max)(1, ListView_GetCountPerPage(list));
            const int delta = (std::min)(top, (std::max)(0, count - page)) - ListView_GetTopIndex(list);
            if (delta) ListView_Scroll(list, 0, delta * FluentMediaRowHeight(list));
        }
    }
    else if (targetRow >= 0) SelectLocalBrowseRow(list, targetRow);
    if (visible) SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(list, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_NOERASE);
}

static void ActivateLocalRow(HWND hDlg, int row)
{
    if (row < 0) return;
    if (!g_openLocalFolder.empty()) {
        if (static_cast<size_t>(row) >= g_localRows.size()) return;
        const auto& entry = g_localRows[row];
        if (entry.isFolder) SetLocalFolderView(hDlg, entry.path);
        else StartLocalRow(hDlg, row);
    }
    else if (static_cast<size_t>(row) < g_localFolders.size()) {
        g_localFolderSelection = g_localFolders[row];
        SetLocalFolderView(hDlg, g_localFolderSelection);
    }
}

static void ChooseLocalFolder(HWND hDlg)
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return;
    std::wstring folder;
    {
        IFileOpenDialog* dialog = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&dialog)))) {
            DWORD options = 0;
            if (SUCCEEDED(dialog->GetOptions(&options)) &&
                SUCCEEDED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST))) {
                dialog->SetTitle(Tr("folders.add", L"Добавить папку"));
                if (SUCCEEDED(dialog->Show(hDlg))) {
                    IShellItem* item = nullptr;
                    if (SUCCEEDED(dialog->GetResult(&item))) {
                        PWSTR path = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                            folder = std::filesystem::path(path).lexically_normal().make_preferred().wstring();
                            CoTaskMemFree(path);
                        }
                        item->Release();
                    }
                }
            }
            dialog->Release();
        }
    }
    CoUninitialize();
    if (folder.empty() || folder.size() > kLocalMaxPathChars) return;
    const auto existing = std::find_if(g_localFolders.begin(), g_localFolders.end(),
        [&](const auto& path) { return SameLocalPath(path, folder); });
    if (existing == g_localFolders.end()) {
        if (g_localFolders.size() >= kLocalMaxFolders) {
            MessageBoxW(hDlg, Tr("folders.limit", L"Список папок заполнен."), MAIN_WINDOW_TITLE, MB_OK | MB_ICONINFORMATION);
            return;
        }
        g_localFolders.push_back(folder);
        SaveAppSettings();
    }
    g_localFolderSelection = std::move(folder);
    SetLocalFolderView(hDlg, {});
    SetFocus(GetDlgItem(hDlg, IDC_FOLDER_LIST));
}

static void StoreLocalTrackRowInfo(HWND list, size_t row, LocalTrackInfo info)
{
    auto& entry = g_localRows[row];
    const bool redraw = info.title != entry.info.title || info.artist != entry.info.artist ||
        info.album != entry.info.album || info.thumbnail != entry.info.thumbnail;
    if (info.thumbnail.empty() && !entry.info.thumbnail.empty()) {
        g_localThumbnailOrder.erase(std::remove(g_localThumbnailOrder.begin(), g_localThumbnailOrder.end(), row),
            g_localThumbnailOrder.end());
    }
    else if (!info.thumbnail.empty() && entry.info.thumbnail.empty()) {
        constexpr size_t kMaxLocalThumbnails = 256;
        if (g_localThumbnailOrder.size() == kMaxLocalThumbnails) {
            auto& oldest = g_localRows[g_localThumbnailOrder.front()];
            std::vector<uint32_t>{}.swap(oldest.info.thumbnail);
            oldest.probed = false;
            g_localThumbnailOrder.pop_front();
        }
        g_localThumbnailOrder.push_back(row);
    }
    entry.info = std::move(info);
    entry.probed = true;
    if (redraw) InvalidateStationRow(list, static_cast<int>(row));
}

struct LocalCoverDialogState {
    std::wstring path;
    UINT_PTR token = 0;
    std::vector<std::shared_ptr<const LocalCoverPreview>> previews;
    size_t selected = 0;
    LocalArtworkCandidates candidates;
    std::unique_ptr<Gdiplus::Bitmap> image;
    HFONT titleFont = nullptr, fileFont = nullptr, buttonFont = nullptr;
    std::wstring previousLabel, nextLabel;
    std::wstring savedBackupPath;
    bool highContrast = false;
    bool canEmbed = false;
    bool loading = false;
    bool saving = false;
    unsigned long resumeGeneration = 0;
    int64_t resumeMs = 0;
    bool resumeAutoAdvance = false;

    std::shared_ptr<const LocalCoverPreview> Current() const {
        return previews.empty() ? nullptr : previews[selected];
    }
};

static void ApplyLocalCoverChrome(HWND dialog, LocalCoverDialogState& state)
{
    HIGHCONTRASTW contrast{ sizeof(contrast) };
    state.highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON);
    const BOOL dark = !state.highContrast && GetRValue(g_fluent.paper) < 128;
    const COLORREF caption = state.highContrast ? 0xFFFFFFFF : g_fluent.paper;
    const COLORREF text = state.highContrast ? 0xFFFFFFFF : g_fluent.ink;
    DwmSetWindowAttribute(dialog, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    DwmSetWindowAttribute(dialog, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
    DwmSetWindowAttribute(dialog, 36 /* DWMWA_TEXT_COLOR */, &text, sizeof(text));
    DwmSetWindowAttribute(dialog, kDwmWindowCornerPreferenceAttribute, &kDwmCornerRound, sizeof(kDwmCornerRound));
}

static void UpdateLocalCoverActions(HWND dialog, const LocalCoverDialogState& state)
{
    const bool available = state.canEmbed && !state.loading && !state.saving;
    EnableWindow(GetDlgItem(dialog, IDOK), available);
    EnableWindow(GetDlgItem(dialog, IDC_LOCAL_COVER_PREV), available && state.selected > 0);
    EnableWindow(GetDlgItem(dialog, IDC_LOCAL_COVER_NEXT),
        available && (state.selected + 1 < state.previews.size() || state.candidates.HasMore()));
    EnableWindow(GetDlgItem(dialog, IDCANCEL), !state.saving);
}

static void ResumeLocalPlaybackAfterCover(HWND main, LocalCoverDialogState& state, bool saved)
{
    const auto generation = state.resumeGeneration;
    state.resumeGeneration = 0;
    const auto* path = g_localQueue->Current();
    if (!generation || generation != g_playbackGeneration.load() || g_isReallyExiting ||
        !g_localMode || g_localInProgress || !path || !SameLocalPath(*path, state.path)) return;

    const auto duration = g_localNowPlaying.durationMs;
    const auto position = duration > 0 ? (std::min)(state.resumeMs, duration - 1) : state.resumeMs;
    const bool retainInfo = !saved && g_localTrackInfoReady;
    g_localInProgress = true;
    g_localAutoAdvance = state.resumeAutoAdvance;
    g_localAdvanceOnError = false;
    g_localTrackInfoReady = retainInfo;
    g_localPositionMs = position;
    g_localElapsedSeconds = static_cast<int>(position / 1000);
    g_nowPlayingStatus = retainInfo ? std::wstring{} : TrString("folders.opening", L"Открытие файла...");
    g_limiterRiderStatus.clear();
    g_lufsNormalizerStatus.clear();
    g_localGeneration = QueuePlaybackRequest({ PlaybackRequestKind::Local, 0, {}, *path, position,
        retainInfo, g_localTrackPreGain });
    InvalidateLocalTrackRow(main, path);
    SyncLocalSeek(main);
    UpdatePlayPauseButtonIcon(main);
    InvalidateNowPlayingBar(main);
}

static void SaveLocalCover(HWND dialog, LocalCoverDialogState& state)
{
    const auto token = RequestLocalCover(dialog, { LocalCoverOperation::Save, {}, state.Current() });
    if (token) {
        state.token = token;
        return;
    }
    state.saving = false;
    SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, Tr("local_cover.failed", L"Не удалось обработать файл."));
    UpdateLocalCoverActions(dialog, state);
    ResumeLocalPlaybackAfterCover(GetWindow(dialog, GW_OWNER), state, false);
}

static void ShowLocalCoverVariant(HWND dialog, LocalCoverDialogState& state)
{
    const auto preview = state.Current();
    if (!preview) return;
    state.image.reset();
    IStream* stream = SHCreateMemStream(preview->image.jpeg.data(), static_cast<UINT>(preview->image.jpeg.size()));
    if (stream) {
        {
            Gdiplus::Bitmap decoded(stream);
            if (decoded.GetLastStatus() == Gdiplus::Ok) {
                state.image.reset(decoded.Clone(0, 0, static_cast<int>(decoded.GetWidth()),
                    static_cast<int>(decoded.GetHeight()), PixelFormat32bppPARGB));
            }
        }
        stream->Release();
    }
    const auto index = TrString("local_cover.variant", L"Вариант") + L" " + std::to_wstring(state.selected + 1);
    SetDlgItemTextW(dialog, IDC_LOCAL_COVER_VARIANT, index.c_str());
    InvalidateRect(GetDlgItem(dialog, IDC_LOCAL_COVER_IMAGE), nullptr, FALSE);
}

static bool DrawLocalCoverControl(HWND dialog, HDC targetDC, const RECT& target, UINT id,
    const LocalCoverDialogState& state, HWND button = nullptr, UINT buttonState = 0)
{
    const bool artwork = id == IDC_LOCAL_COVER_IMAGE;
    const bool status = id == IDC_LOCAL_COVER_STATUS;
    const bool nav = id == IDC_LOCAL_COVER_PREV || id == IDC_LOCAL_COVER_NEXT;
    const bool primary = id == IDOK;
    if (!artwork && !status && !nav && !primary && id != IDCANCEL) return false;
    const int width = target.right - target.left, height = target.bottom - target.top;
    if (width < 4 || height < 4) return true;
    const auto argb = [](COLORREF color) {
        return Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color));
    };
    const HDC buffer = CreateCompatibleDC(targetDC);
    const HBITMAP bitmap = buffer ? CreateCompatibleBitmap(targetDC, width, height) : nullptr;
    const HGDIOBJ old = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    const bool buffered = old && old != HGDI_ERROR;
    const HDC dc = buffered ? buffer : targetDC;
    const RECT rc = buffered ? RECT{ 0, 0, width, height } : target;
    const float dpiScale = static_cast<float>(GetDpiForWindow(dialog)) / 96.0f;
    const bool disabled = button && ((buttonState & CDIS_DISABLED) || !IsWindowEnabled(button));
    const bool pressed = button && !disabled && (buttonState & CDIS_SELECTED);
    const bool hot = button && !disabled && ((buttonState & CDIS_HOT) || GetPropW(button, L"FluentHot"));
    const bool focused = button && !disabled && GetFocus() == button &&
        !(SendMessageW(button, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
    const bool accent = primary && !disabled;
    const bool solidAccent = accent && g_fluent.highContrast;
    const auto highlight = GetFluentHighlight(hot, pressed);
    COLORREF fill = artwork || nav ? g_fluent.panel : g_fluent.paper;
    if (artwork && !state.highContrast) {
        fill = MixFluentColors(g_fluent.panel, g_fluent.paper, 55);
    }
    else if (accent) {
        fill = highlight.fill;
    }
    else if (pressed || hot) {
        fill = g_fluent.selected;
    }
    FillFluentRect(dc, rc, artwork || nav ? g_fluent.paper : g_fluent.panel);
    if (status) {
        const HWND control = GetDlgItem(dialog, IDC_LOCAL_COVER_STATUS);
        wchar_t label[256]{};
        if (GetWindowTextW(control, label, ARRAYSIZE(label)) > 0) {
            const auto font = reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0));
            const auto previousFont = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
            const auto previousColor = SetTextColor(dc, g_fluent.ink);
            const int previousMode = SetBkMode(dc, TRANSPARENT);
            constexpr UINT flags = DT_CENTER | DT_WORDBREAK | DT_NOPREFIX;
            RECT measure{ 0, 0, width, 0 };
            DrawTextW(dc, label, -1, &measure, flags | DT_CALCRECT);
            RECT text = rc;
            text.top += (std::max)(0L, (height - measure.bottom) / 2);
            DrawTextW(dc, label, -1, &text, flags);
            SetBkMode(dc, previousMode);
            SetTextColor(dc, previousColor);
            SelectObject(dc, previousFont);
        }
    }
    else {
        Gdiplus::Graphics graphics(dc);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        Gdiplus::GraphicsPath outline;
        AddFluentRoundedRect(outline, { rc.left + 0.5f, rc.top + 0.5f, width - 1.0f, height - 1.0f },
            (artwork ? 8.0f : 6.0f) * dpiScale);
        Gdiplus::SolidBrush background(argb(fill));
        graphics.FillPath(&background, &outline);
        if (!solidAccent) {
            const COLORREF edge = artwork && !state.highContrast ? MixFluentColors(g_fluent.line, g_fluent.paper, 65) :
                pressed && !accent ? g_fluent.accent : g_fluent.line;
            Gdiplus::Pen border(argb(edge));
            graphics.DrawPath(&border, &outline);
        }
        if (focused) {
            const float inset = 3.0f * dpiScale;
            if (width > 2 * inset && height > 2 * inset) {
                Gdiplus::GraphicsPath focus;
                AddFluentRoundedRect(focus, { rc.left + inset, rc.top + inset, width - 2 * inset, height - 2 * inset },
                    inset);
                Gdiplus::Pen ring(argb(solidAccent ? g_fluent.onAccent : g_fluent.accent), dpiScale);
                graphics.DrawPath(&ring, &focus);
            }
        }
        if (artwork && state.image && state.image->GetLastStatus() == Gdiplus::Ok) {
            const auto imgW = static_cast<float>(state.image->GetWidth());
            const auto imgH = static_cast<float>(state.image->GetHeight());
            const float padding = 10.0f * dpiScale;
            if (imgW && imgH && width > 2 * padding && height > 2 * padding) {
                const float scale = (std::min)({ 1.0f, (width - 2 * padding) / imgW, (height - 2 * padding) / imgH });
                const float drawW = imgW * scale, drawH = imgH * scale;
                graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                graphics.DrawImage(state.image.get(), rc.left + (width - drawW) / 2,
                    rc.top + (height - drawH) / 2, drawW, drawH);
            }
        }
    }
    if (nav) {
        const COLORREF glyphColor = !disabled ? g_fluent.ink :
            state.highContrast ? GetSysColor(COLOR_GRAYTEXT) : MixFluentColors(g_fluent.subtle, fill, 52);
        DrawUiIcon(dc, rc, id == IDC_LOCAL_COVER_PREV ? L'\uE76B' : L'\uE76C',
            MulDiv(16, GetDpiForWindow(dialog), 96), glyphColor);
    }
    else if (artwork && !state.image) {
        DrawUiIcon(dc, rc, L'\uEB9F', FluentLargePx(16), g_fluent.subtle);
    }
    else if (button) {
        wchar_t label[128]{};
        GetWindowTextW(button, label, ARRAYSIZE(label));
        RECT text = rc;
        InflateRect(&text, -MulDiv(8, GetDpiForWindow(dialog), 96), 0);
        const HFONT font = primary && state.buttonFont ? state.buttonFont :
            reinterpret_cast<HFONT>(SendMessageW(button, WM_GETFONT, 0, 0));
        DrawFluentText(dc, text, label, font, accent ? highlight.ink :
            disabled ? g_fluent.subtle : g_fluent.ink, DT_CENTER);
    }
    if (buffered) {
        BitBlt(targetDC, target.left, target.top, width, height, buffer, 0, 0, SRCCOPY);
        SelectObject(buffer, old);
    }
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
    return true;
}

static INT_PTR CALLBACK LocalCoverDialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_INITDIALOG) {
        auto* state = reinterpret_cast<LocalCoverDialogState*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        SetWindowTextW(dialog, Tr("local_cover.title", L"Обложка трека"));
        ApplyLocalCoverChrome(dialog, *state);
        SetDlgItemTextW(dialog, IDOK, Tr("local_cover.embed", L"Встроить в файл"));
        SetDlgItemTextW(dialog, IDCANCEL, Tr("local_cover.cancel", L"Отмена"));
        const auto fileName = std::filesystem::path(state->path).filename().wstring();
        SetDlgItemTextW(dialog, IDC_LOCAL_COVER_FILE, fileName.c_str());
        SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, Tr("local_cover.search", L"Поиск обложки…"));
        const int dpi = GetDpiForWindow(dialog);
        state->titleFont = CreateFluentFont(MulDiv(14, dpi, 72), FW_SEMIBOLD);
        state->fileFont = CreateFluentFont(MulDiv(9, dpi, 72));
        state->buttonFont = CreateFluentFont(MulDiv(10, dpi, 72), FW_SEMIBOLD);
        if (state->titleFont) SendDlgItemMessageW(dialog, IDC_LOCAL_COVER_TRACK, WM_SETFONT,
            reinterpret_cast<WPARAM>(state->titleFont), TRUE);
        if (state->fileFont) SendDlgItemMessageW(dialog, IDC_LOCAL_COVER_FILE, WM_SETFONT,
            reinterpret_cast<WPARAM>(state->fileFont), TRUE);
        state->previousLabel = TrString("local_cover.previous", L"Предыдущая обложка");
        state->nextLabel = TrString("local_cover.next", L"Следующая обложка");
        const HWND tooltip = CreateTooltipWindow(dialog);
        const HWND previous = GetDlgItem(dialog, IDC_LOCAL_COVER_PREV);
        const HWND next = GetDlgItem(dialog, IDC_LOCAL_COVER_NEXT);
        SetWindowTextW(previous, state->previousLabel.c_str());
        SetWindowTextW(next, state->nextLabel.c_str());
        for (const HWND button : { previous, next, GetDlgItem(dialog, IDOK), GetDlgItem(dialog, IDCANCEL) }) {
            SetWindowSubclass(button, FluentTransportSubclassProc, 0, 0);
        }
        AddTooltip(tooltip, dialog, previous, state->previousLabel.c_str());
        AddTooltip(tooltip, dialog, next, state->nextLabel.c_str());
        AddTooltip(tooltip, dialog, GetDlgItem(dialog, IDC_LOCAL_COVER_FILE), state->path.c_str());
        state->token = RequestLocalCover(dialog, { LocalCoverOperation::Find, state->path });
        state->loading = state->token != 0;
        UpdateLocalCoverActions(dialog, *state);
        if (!state->token) {
            SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, Tr("local_cover.failed", L"Не удалось обработать файл."));
        }
        return TRUE;
    }

    auto* state = reinterpret_cast<LocalCoverDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (!state) return FALSE;
    switch (message) {
    case WM_THEMECHANGED:
    case WM_SETTINGCHANGE:
        ApplyLocalCoverChrome(dialog, *state);
        RedrawWindow(dialog, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
        return FALSE;
    case WM_ERASEBKGND:
    {
        const HDC dc = reinterpret_cast<HDC>(wParam);
        RECT body{}, status{};
        GetClientRect(dialog, &body);
        FillFluentRect(dc, body, g_fluent.paper);
        if (GetWindowRect(GetDlgItem(dialog, IDC_LOCAL_COVER_STATUS), &status)) {
            MapWindowPoints(HWND_DESKTOP, dialog, reinterpret_cast<POINT*>(&status), 2);
            const LONG top = status.top - MulDiv(6, GetDpiForWindow(dialog), 96);
            FillFluentRect(dc, { body.left, top, body.right, body.bottom }, g_fluent.panel);
            FillFluentRect(dc, { body.left, top, body.right, top + 1 }, g_fluent.line);
        }
        return TRUE;
    }
    case WM_CTLCOLORSTATIC:
    {
        const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
        const HDC dc = reinterpret_cast<HDC>(wParam);
        const bool status = id == IDC_LOCAL_COVER_STATUS;
        SetBkColor(dc, status ? g_fluent.panel : g_fluent.paper);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, id == IDC_LOCAL_COVER_FILE || id == IDC_LOCAL_COVER_VARIANT ?
            g_fluent.subtle : g_fluent.ink);
        SetDCBrushColor(dc, status ? g_fluent.panel : g_fluent.paper);
        return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
    }
    case WM_DRAWITEM:
    {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        return (item.CtlID == IDC_LOCAL_COVER_IMAGE || item.CtlID == IDC_LOCAL_COVER_STATUS) &&
            DrawLocalCoverControl(dialog, item.hDC, item.rcItem, item.CtlID, *state);
    }
    case WM_NOTIFY:
    {
        const auto& header = *reinterpret_cast<const NMHDR*>(lParam);
        if (header.code == NM_CUSTOMDRAW) {
            const auto& draw = *reinterpret_cast<const NMCUSTOMDRAW*>(lParam);
            if (draw.dwDrawStage == CDDS_PREPAINT &&
                DrawLocalCoverControl(dialog, draw.hdc, draw.rc, static_cast<UINT>(header.idFrom),
                    *state, header.hwndFrom, draw.uItemState)) {
                SetWindowLongPtrW(dialog, DWLP_MSGRESULT, CDRF_SKIPDEFAULT);
                return TRUE;
            }
        }
        return FALSE;
    }
    case WM_APP_LOCAL_COVER_TAGS:
    {
        LocalCoverFileInfo info;
        if (wParam != state->token || !TakeLocalCoverTags(state->token, info)) return TRUE;
        SetDlgItemTextW(dialog, IDC_LOCAL_COVER_TRACK, info.title.c_str());
        if (!info.album.empty()) {
            if (!info.artist.empty()) info.artist += L" \u00B7 ";
            info.artist += info.album;
        }
        SetDlgItemTextW(dialog, IDC_LOCAL_COVER_ARTIST, info.artist.c_str());
        return TRUE;
    }
    case WM_APP_LOCAL_COVER_STOPPED:
        if (!state->saving || wParam != state->resumeGeneration) return TRUE;
        if (lParam < 0 || wParam != g_playbackGeneration.load() || g_isReallyExiting) {
            state->resumeGeneration = 0;
            state->saving = false;
            SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, Tr("local_cover.failed", L"Не удалось обработать файл."));
            UpdateLocalCoverActions(dialog, *state);
            return TRUE;
        }
        state->resumeMs = lParam;
        SaveLocalCover(dialog, *state);
        return TRUE;
    case WM_APP_LOCAL_COVER:
    {
        LocalCoverResult result;
        if (wParam != state->token || !TakeLocalCoverResult(state->token, result)) return TRUE;
        if (state->loading) state->candidates = std::move(result.candidates);
        state->loading = false;
        state->saving = false;
        std::wstring status;
        state->canEmbed = false;
        switch (result.status) {
        case LocalCoverStatus::Preview:
        {
            state->selected = state->previews.size();
            state->previews.push_back(std::move(result.preview));
            state->canEmbed = true;
            ShowLocalCoverVariant(dialog, *state);
            break;
        }
        case LocalCoverStatus::Saved:
        {
            const auto found = g_localRowByPath.find(state->path);
            if (const auto preview = state->Current(); found != g_localRowByPath.end() && preview) {
                LocalTrackInfo info;
                info.artist = preview->artist;
                info.title = preview->title;
                info.album = preview->album;
                info.durationSeconds = g_localRows[found->second].info.durationSeconds;
                info.durationMs = g_localRows[found->second].info.durationMs;
                info.thumbnail = std::move(result.thumbnail);
                const HWND list = GetDlgItem(GetWindow(dialog, GW_OWNER), IDC_FOLDER_LIST);
                if (!info.thumbnail.empty()) StoreLocalTrackRowInfo(list, found->second, std::move(info));
                else {
                    g_localRows[found->second].probed = false;
                    g_localProbeTop = -1;
                    InvalidateStationRow(list, static_cast<int>(found->second));
                }
            }
            state->savedBackupPath = std::move(result.recoveryPath);
            ShowWindow(dialog, SW_HIDE);
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        case LocalCoverStatus::MissingTags:
            status = TrString("local_cover.missing_tags", L"В файле должны быть теги названия и исполнителя.");
            break;
        case LocalCoverStatus::NoImage:
            state->canEmbed = !state->previews.empty();
            status = state->canEmbed ? TrString("local_cover.no_more", L"Других доступных обложек нет.") :
                TrString("local_cover.not_found", L"Не удалось найти обложку.");
            break;
        case LocalCoverStatus::Busy:
            status = TrString("local_cover.busy", L"Файл занят. Освободите файл и повторите сохранение.");
            state->canEmbed = !state->previews.empty();
            break;
        case LocalCoverStatus::Changed:
            status = TrString("local_cover.changed", L"Файл изменился. Откройте поиск заново.");
            break;
        case LocalCoverStatus::Unsupported:
            status = TrString("local_cover.unsupported", L"Этот файл нельзя безопасно изменить.");
            break;
        default:
            status = TrString("local_cover.failed", L"Не удалось обработать файл.");
            state->canEmbed = !state->previews.empty() && result.recoveryPath.empty();
            break;
        }
        SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, status.c_str());
        UpdateLocalCoverActions(dialog, *state);
        ResumeLocalPlaybackAfterCover(GetWindow(dialog, GW_OWNER), *state, false);
        if (!result.recoveryPath.empty()) {
            const auto text = TrString("local_cover.backup", L"Копия исходного файла сохранена здесь:") +
                L"\r\n" + result.recoveryPath;
            MessageBoxW(dialog, text.c_str(), Tr("local_cover.title", L"Обложка трека"), MB_OK | MB_ICONINFORMATION);
        }
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_LOCAL_COVER_PREV && state->canEmbed && !state->loading && !state->saving &&
            state->selected > 0) {
            --state->selected;
            ShowLocalCoverVariant(dialog, *state);
            SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, L"");
            UpdateLocalCoverActions(dialog, *state);
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_LOCAL_COVER_NEXT && state->canEmbed && !state->loading && !state->saving) {
            if (state->selected + 1 < state->previews.size()) {
                ++state->selected;
                ShowLocalCoverVariant(dialog, *state);
                SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, L"");
            }
            else if (state->candidates.HasMore()) {
                const auto token = RequestLocalCover(dialog,
                    { LocalCoverOperation::Next, {}, state->Current(), std::move(state->candidates) });
                if (token) {
                    state->token = token;
                    state->loading = true;
                    SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS,
                        Tr("local_cover.search_next", L"Загрузка следующей обложки…"));
                }
            }
            UpdateLocalCoverActions(dialog, *state);
            return TRUE;
        }
        if (LOWORD(wParam) == IDOK) {
            if (state->Current() && state->canEmbed && !state->loading && !state->saving) {
                state->saving = true;
                UpdateLocalCoverActions(dialog, *state);
                SetDlgItemTextW(dialog, IDC_LOCAL_COVER_STATUS, Tr("local_cover.saving", L"Встраивание обложки…"));
                const auto* playing = g_localMode && g_localInProgress ? g_localQueue->Current() : nullptr;
                if (playing && SameLocalPath(*playing, state->path)) {
                    state->resumeAutoAdvance = g_localAutoAdvance;
                    g_localInProgress = g_localAutoAdvance = false;
                    g_nowPlayingStatus = TrString("status.stopped", L"Остановлено");
                    PlaybackRequest stop;
                    stop.localCoverDialog = dialog;
                    stop.stopTargetGeneration = g_localGeneration;
                    stop.startMs = g_localPositionMs;
                    state->resumeGeneration = QueuePlaybackRequest(std::move(stop));
                    const HWND main = GetWindow(dialog, GW_OWNER);
                    UpdatePlayPauseButtonIcon(main);
                    InvalidateLocalTrackRow(main, playing);
                    InvalidateNowPlayingBar(main);
                }
                else {
                    SaveLocalCover(dialog, *state);
                }
            }
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            if (!state->saving) EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        if (!state->saving) EndDialog(dialog, IDCANCEL);
        return TRUE;
    case WM_DESTROY:
        if (state->token) CancelLocalCover(state->token);
        for (HFONT font : { state->titleFont, state->fileFont, state->buttonFont }) {
            if (font) DeleteObject(font);
        }
        return TRUE;
    }
    return FALSE;
}

static void ShowLocalFoldersMenu(HWND hDlg, HWND list, POINT point)
{
    int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    if (point.x == -1 && point.y == -1) {
        RECT rect{};
        if (row < 0 || !ListView_GetItemRect(list, row, &rect, LVIR_BOUNDS)) GetClientRect(list, &rect);
        point = { rect.left + FluentPx(8), rect.top + FluentPx(8) };
        ClientToScreen(list, &point);
    }
    else {
        LVHITTESTINFO hit{};
        hit.pt = point;
        ScreenToClient(list, &hit.pt);
        row = ListView_HitTest(list, &hit);
        if (row >= 0) {
            ListView_SetItemState(list, row, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
            ListView_SetSelectionMark(list, row);
        }
    }
    const bool insideFolder = !g_openLocalFolder.empty();
    std::wstring trackPath;
    if (insideFolder) {
        if (row < 0 || static_cast<size_t>(row) >= g_localRows.size()) return;
        const auto& entry = g_localRows[row];
        if (entry.isFolder || !SupportsLocalCoverEditing(entry.path)) return;
        trackPath = entry.path;
    }
    const HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kAddFolder = 1;
    constexpr UINT kRemoveFolder = 2;
    constexpr UINT kAddCover = 3;
    const UINT addCommand = insideFolder ? kAddCover : kAddFolder;
    AppendMenuW(menu, MF_STRING, addCommand, insideFolder ?
        Tr("local_cover.menu", L"Добавить или заменить обложку…") : Tr("folders.add", L"Добавить папку"));
    const HBITMAP addIcon = CreateMenuGlyphBitmap(hDlg, insideFolder ? L"\uEB9F" : L"\uE710");
    SetMenuItemBitmapByCommand(menu, addCommand, addIcon);
    HBITMAP removeIcon = nullptr;
    if (!insideFolder && row >= 0 && static_cast<size_t>(row) < g_localFolders.size()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kRemoveFolder, Tr("folders.remove", L"Убрать из списка"));
        removeIcon = CreateMenuGlyphBitmap(hDlg, L"\uE738");
        SetMenuItemBitmapByCommand(menu, kRemoveFolder, removeIcon);
    }
    const UINT command = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        point.x, point.y, 0, hDlg, nullptr);
    DestroyMenu(menu);
    if (addIcon) DeleteObject(addIcon);
    if (removeIcon) DeleteObject(removeIcon);
    if (command == kAddCover) {
        LocalCoverDialogState state{ std::move(trackPath) };
        const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_LOCAL_COVER),
            hDlg, LocalCoverDialogProc, reinterpret_cast<LPARAM>(&state));
        ResumeLocalPlaybackAfterCover(hDlg, state, result == IDOK);
        if (result == IDOK && ShouldEnsureForeground(hDlg)) {
            SetForegroundWindow(hDlg);
        }
        if (result == IDOK && !state.savedBackupPath.empty()) {
            const auto text = TrString("local_cover.backup", L"Копия исходного файла сохранена здесь:") +
                L"\r\n" + state.savedBackupPath;
            MessageBoxW(hDlg, text.c_str(), Tr("local_cover.title", L"Обложка трека"), MB_OK | MB_ICONINFORMATION);
        }
    }
    if (command == kAddFolder) ChooseLocalFolder(hDlg);
    if (command == kRemoveFolder && row >= 0 && static_cast<size_t>(row) < g_localFolders.size()) {
        const auto& folder = g_localFolders[row];
        if (SameLocalPath(folder, g_localQueue->rootFolder)) {
            g_localQueue->removed = true;
            g_localAutoAdvance = false;
        }
        for (const auto& track : { &g_lastPlayedLocal, &g_previousPlayedLocal }) {
            if (track->queue && SameLocalPath(folder, track->queue->rootFolder)) {
                track->queue->removed = true;
            }
        }
        auto& unavailable = g_unavailableLocalFolders;
        unavailable.erase(std::remove_if(unavailable.begin(), unavailable.end(),
            [&](const auto& path) { return SameLocalPath(path, folder); }), unavailable.end());
        g_localFolders.erase(g_localFolders.begin() + row);
        if (!FindLocalFolderRoot(g_lastLocalFolder)) g_lastLocalFolder.clear();
        g_localFolderSelection = g_localFolders.empty() ? std::wstring{} :
            g_localFolders[(std::min)(static_cast<size_t>(row), g_localFolders.size() - 1)];
        SaveAppSettings();
        SetLocalFolderView(hDlg, {});
    }
}

static void RequestVisibleLocalTracks(HWND list)
{
    if (g_localFolderRefreshing || g_localRows.empty()) return;
    const int top = (std::max)(0, ListView_GetTopIndex(list));
    if (top == g_localProbeTop) return;
    g_localProbeTop = top;
    const size_t end = (std::min)(g_localRows.size(),
        static_cast<size_t>(top + (std::max)(1, ListView_GetCountPerPage(list)) + 1));
    std::vector<std::wstring> files;
    for (size_t i = top; i < end; ++i) {
        if (!g_localRows[i].isFolder && !g_localRows[i].probed) files.push_back(g_localRows[i].path);
    }
    RequestLocalTrackInfo(GetParent(list), g_localFolderRevision, std::move(files));
}

static void PaintFluentFolders(HWND list, HDC dc, const RECT& client, const RECT& damage)
{
    FillFluentRect(dc, damage, g_fluent.paper);
    const bool inside = !g_openLocalFolder.empty();
    if (!ListView_GetItemCount(list)) {
        const bool unavailable = !g_localFolderLoading && inside && std::any_of(g_unavailableLocalFolders.begin(),
            g_unavailableLocalFolders.end(), [](const auto& path) { return SameLocalPath(path, g_openLocalFolder); });
        const wchar_t* text = g_localFolderLoading ? Tr("folders.loading", L"Загрузка...") :
            unavailable ? Tr("folders.unavailable", L"Папка недоступна") :
            inside ? Tr("folders.no_files", L"Нет подпапок или музыкальных файлов") : Tr("folders.empty", L"Нет добавленных папок");
        DrawFluentText(dc, client, text, hListboxFont, unavailable ? g_fluent.warning : g_fluent.subtle, DT_CENTER);
        return;
    }
    const int selectedRow = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    const bool trackSelected = inside && selectedRow >= 0 &&
        static_cast<size_t>(selectedRow) < g_localRows.size() && !g_localRows[selectedRow].isFolder;
    const auto* activePath = g_localInProgress && !trackSelected ? g_localQueue->Current() : nullptr;
    for (int i = (std::max)(0, ListView_GetTopIndex(list)); i < ListView_GetItemCount(list); ++i) {
        RECT row{};
        if (!ListView_GetItemRect(list, i, &row, LVIR_BOUNDS) || row.top >= damage.bottom) break;
        if (row.bottom <= damage.top || static_cast<size_t>(i) >= (inside ? g_localRows.size() : g_localFolders.size())) continue;
        row.left = client.left;
        row.right = client.right;
        const UINT state = ListView_GetItemState(list, i, LVIS_SELECTED | LVIS_FOCUSED);
        const auto* entry = inside ? &g_localRows[i] : nullptr;
        const auto* track = entry && !entry->isFolder ? entry : nullptr;
        const bool selected = (state & LVIS_SELECTED) != 0;
        const bool playing = track && activePath && *activePath == track->path;
        const auto highlight = track && (selected || playing) ? FluentListRowState::Accented :
            selected ? FluentListRowState::Selected : FluentListRowState::Normal;
        DrawFluentListRow(dc, list, row, highlight, (state & LVIS_FOCUSED) != 0, (i & 1) != 0);
        const int size = FluentPx(inside ? kFluentMediaThumbnailSize : kFluentCatalogTileSize);
        const int middle = (row.top + row.bottom) / 2;
        const int left = row.left + FluentPx(9);
        const RECT art = { left, middle - size / 2, left + size, middle - size / 2 + size };
        if (!track || !DrawThumbnailPixels(dc, art, track->info.thumbnail, kLocalThumbnailSize)) {
            FillFluentShape(dc, art, g_fluent.panel, FluentPx(kFluentMediaCornerRadius));
            DrawUiIcon(dc, art, track ? kTrackThumbnailPlaceholderGlyph[0] : L'\uE8B7',
                FluentLargePx(16), g_fluent.subtle);
        }

        const int textLeft = art.right + FluentPx(8), textRight = row.right - FluentPx(12);
        const int lineHeight = FluentPx(17);
        if (track) {
            const auto& info = track->info;
            const int top = middle - (lineHeight * 3) / 2;
            DrawFluentText(dc, { textLeft, top, textRight, top + lineHeight },
                info.title.empty() ? track->name.c_str() : info.title.c_str(), g_hFluentListHeadingFont, g_fluent.ink);
            DrawFluentText(dc, { textLeft, top + lineHeight, textRight, top + 2 * lineHeight },
                info.artist.c_str(), hListboxFont, g_fluent.ink);
            DrawFluentText(dc, { textLeft, top + 2 * lineHeight, textRight, top + 3 * lineHeight },
                info.album.c_str(), g_hFluentStationNameFont, g_fluent.subtle);
        }
        else if (entry) {
            DrawFluentText(dc, { textLeft, row.top, textRight, row.bottom },
                entry->name.c_str(), g_hFluentListHeadingFont, g_fluent.ink);
        }
        else {
            const auto& path = g_localFolders[i];
            auto name = std::filesystem::path(path).filename().wstring();
            if (name.empty()) name = path;
            const bool unavailable = std::any_of(g_unavailableLocalFolders.begin(), g_unavailableLocalFolders.end(),
                [&](const auto& missing) { return SameLocalPath(missing, path); });
            RECT nameRect{ textLeft, middle - lineHeight, textRight, middle };
            if (unavailable) {
                const auto status = L"\u00B7 " + TrString("folders.unavailable", L"Папка недоступна");
                const auto font = g_hFluentListHeadingFont ? g_hFluentListHeadingFont : GetStockObject(DEFAULT_GUI_FONT);
                const auto previous = SelectObject(dc, font);
                SIZE nameSize{}, statusSize{};
                GetTextExtentPoint32W(dc, name.c_str(), static_cast<int>(name.size()), &nameSize);
                GetTextExtentPoint32W(dc, status.c_str(), static_cast<int>(status.size()), &statusSize);
                SelectObject(dc, previous);

                const LONG gap = FluentPx(4);
                const LONG statusWidth = (std::min)(statusSize.cx + 1,
                    (std::max)(0L, nameRect.right - nameRect.left - gap - FluentPx(16)));
                if (statusWidth > 0) {
                    nameRect.right = (std::min)(nameRect.left + nameSize.cx + 1, nameRect.right - gap - statusWidth);
                    DrawFluentText(dc, { nameRect.right + gap, nameRect.top, textRight, nameRect.bottom },
                        status.c_str(), g_hFluentListHeadingFont, g_fluent.warning);
                }
            }
            DrawFluentText(dc, nameRect, name.c_str(), g_hFluentListHeadingFont, g_fluent.ink);
            DrawFluentText(dc, { textLeft, middle, textRight, middle + lineHeight },
                path.c_str(), g_hFluentStationNameFont, g_fluent.subtle);
        }
    }
}

static struct {
    HWND window = nullptr;
    HWND list = nullptr;
    RECT bounds{};
    int thumbTop = 0, thumbBottom = 0;
    bool hot = false;
} g_fluentListScrollbar;

static LRESULT CALLBACK FluentListScrollbarProc(HWND window, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    // This surface only paints; the native scrollbar behind it still receives mouse input.
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(window, &paint);
        RECT area{};
        GetClientRect(window, &area);
        auto& bar = g_fluentListScrollbar;
        if (!IsRectEmpty(&area)) {
            const HDC buffer = CreateCompatibleDC(dc);
            const HBITMAP bitmap = buffer ? CreateCompatibleBitmap(dc, area.right, area.bottom) : nullptr;
            const HGDIOBJ old = bitmap ? SelectObject(buffer, bitmap) : nullptr;
            const bool buffered = old && old != HGDI_ERROR;
            const HDC target = buffered ? buffer : dc;
            const COLORREF background = bar.hot ? g_fluent.panel : g_fluent.paper;
            FillFluentRect(target, area, background);
            const int width = (std::min)(static_cast<int>(area.right), FluentPx(bar.hot ? 5 : 3));
            const int left = (area.right - width) / 2;
            FillFluentShape(target, { left, bar.thumbTop, left + width, bar.thumbBottom },
                MixFluentColors(g_fluent.subtle, background, bar.hot ? 78 : 56), (width + 1) / 2);
            if (buffered) {
                BitBlt(dc, 0, 0, area.right, area.bottom, buffer, 0, 0, SRCCOPY);
                SelectObject(buffer, old);
            }
            if (bitmap) DeleteObject(bitmap);
            if (buffer) DeleteDC(buffer);
        }
        EndPaint(window, &paint);
        return 0;
    }
    if (msg == WM_NCDESTROY) {
        g_fluentListScrollbar = {};
        RemoveWindowSubclass(window, FluentListScrollbarProc, subclassId);
    }
    return DefSubclassProc(window, msg, wParam, lParam);
}

static void HideFluentListScrollbar(HWND list)
{
    auto& bar = g_fluentListScrollbar;
    if (bar.list != list) return;
    bar.list = nullptr;
    ShowWindow(bar.window, SW_HIDE);
}

static void SyncFluentListScrollbar(HWND list)
{
    auto& bar = g_fluentListScrollbar;
    SCROLLBARINFO info{ sizeof(info) };
    if (!g_hFluentPaper || g_fluent.highContrast || CompactModeIsActive() || !IsWindowVisible(list) ||
        !(GetWindowLongPtrW(list, GWL_STYLE) & WS_VSCROLL) || !GetScrollBarInfo(list, OBJID_VSCROLL, &info) ||
        (info.rgstate[0] & (STATE_SYSTEM_INVISIBLE | STATE_SYSTEM_OFFSCREEN)) || IsRectEmpty(&info.rcScrollBar)) {
        HideFluentListScrollbar(list);
        return;
    }
    const HWND parent = GetParent(list);
    if (!bar.window) {
        const HWND window = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_CLIPSIBLINGS,
            0, 0, 0, 0, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window) return;
        if (!SetWindowSubclass(window, FluentListScrollbarProc, 0, 0)) {
            DestroyWindow(window);
            return;
        }
        bar.window = window;
    }

    POINT cursor{};
    const bool hot = GetCapture() == list || (GetCursorPos(&cursor) && PtInRect(&info.rcScrollBar, cursor));
    RECT bounds = info.rcScrollBar;
    MapWindowPoints(HWND_DESKTOP, parent, reinterpret_cast<POINT*>(&bounds), 2);
    const int height = bounds.bottom - bounds.top;
    const int top = std::clamp(info.xyThumbTop, 0, height);
    const int bottom = info.rgstate[3] & (STATE_SYSTEM_INVISIBLE | STATE_SYSTEM_UNAVAILABLE)
        ? top : std::clamp(info.xyThumbBottom, top, height);
    const bool reposition = bar.list != list || !EqualRect(&bar.bounds, &bounds);
    const bool repaint = reposition || bar.thumbTop != top || bar.thumbBottom != bottom || bar.hot != hot;
    bar.list = list;
    bar.bounds = bounds;
    bar.hot = hot;
    bar.thumbTop = top;
    bar.thumbBottom = bottom;
    if (reposition) {
        SetWindowPos(bar.window, HWND_TOP, bounds.left, bounds.top, bounds.right - bounds.left, height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    if (repaint) InvalidateRect(bar.window, nullptr, FALSE);
}

static LRESULT CALLBACK FluentBufferedListProc(HWND list, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR listKind)
{
    if (msg == WM_ERASEBKGND) return 1;
    const bool isStationList = listKind == 1;
    const bool isFolderList = listKind == 2;
    const bool isPlaylistCatalog = listKind == 3;
    if ((isFolderList || isPlaylistCatalog) && msg == WM_GETDLGCODE && lParam &&
        reinterpret_cast<MSG*>(lParam)->wParam == VK_RETURN) {
        return DefSubclassProc(list, msg, wParam, lParam) | DLGC_WANTMESSAGE;
    }
    if ((isFolderList || isPlaylistCatalog) && msg == WM_KEYDOWN && wParam == VK_RETURN) {
        if (!(lParam & (1LL << 30))) {
            const int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
            if (isFolderList) ActivateLocalRow(GetParent(list), row);
            else ActivateStationPlaylistRow(GetParent(list), row);
        }
        return 0;
    }
    const auto paintList = isStationList ? PaintFluentStationList :
        isFolderList ? PaintFluentFolders : isPlaylistCatalog ? PaintFluentPlaylistCatalog : PaintFluentHistory;
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint = {};
        const HDC dc = BeginPaint(list, &paint);
        RECT client = {};
        GetClientRect(list, &client);
        const RECT& damage = paint.rcPaint;
        if (!IsRectEmpty(&damage)) {
            if (isStationList) RequestStationThumbnails(list);
            if (isFolderList) RequestVisibleLocalTracks(list);
            const HDC buffer = CreateCompatibleDC(dc);
            const HBITMAP bitmap = buffer ? CreateCompatibleBitmap(dc, client.right, client.bottom) : nullptr;
            if (bitmap) {
                const HGDIOBJ previous = SelectObject(buffer, bitmap);
                paintList(list, buffer, client, damage);
                BitBlt(dc, damage.left, damage.top, damage.right - damage.left, damage.bottom - damage.top,
                    buffer, damage.left, damage.top, SRCCOPY);
                SelectObject(buffer, previous);
                DeleteObject(bitmap);
            }
            else paintList(list, dc, client, damage);
            if (buffer) DeleteDC(buffer);
        }
        EndPaint(list, &paint);
        SyncFluentListScrollbar(list);
        return 0;
    }
    if (msg == WM_PRINTCLIENT) {
        RECT client = {};
        GetClientRect(list, &client);
        paintList(list, reinterpret_cast<HDC>(wParam), client, client);
        return 0;
    }

    if (msg == WM_SHOWWINDOW && !wParam) {
        HideFluentListScrollbar(list);
        if (isStationList) RequestStationThumbnails(nullptr);
    }
    if (msg == WM_NCDESTROY) {
        HideFluentListScrollbar(list);
        RemoveWindowSubclass(list, FluentBufferedListProc, subclassId);
    }
    if (msg == WM_NCMOUSEMOVE && wParam == HTVSCROLL) {
        TRACKMOUSEEVENT tracking{ sizeof(tracking), TME_LEAVE | TME_NONCLIENT, list, 0 };
        TrackMouseEvent(&tracking);
    }
    if (!isStationList && (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_UPDATEUISTATE)) {
        const LRESULT result = DefSubclassProc(list, msg, wParam, lParam);
        InvalidateRect(list, nullptr, FALSE);
        return result;
    }
    const LRESULT result = DefSubclassProc(list, msg, wParam, lParam);
    switch (msg) {
    case WM_NCPAINT:
    case WM_WINDOWPOSCHANGED:
    case WM_VSCROLL:
    case WM_MOUSEWHEEL:
    case WM_NCMOUSEMOVE:
    case WM_NCMOUSELEAVE:
    case WM_CAPTURECHANGED:
        SyncFluentListScrollbar(list);
        break;
    }
    return result;
}

static void CopyHistoryTrackTitle(HWND owner, const std::wstring& title)
{
    if (title.empty()) return;
    const size_t length = (title.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, length);
    if (!data) return;

    if (void* buffer = GlobalLock(data)) {
        memcpy(buffer, title.c_str(), length);
        GlobalUnlock(data);
        if (OpenClipboard(owner)) {
            if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data)) {
                data = nullptr;
            }
            CloseClipboard();
        }
    }
    if (data) GlobalFree(data);
}

static void DrawFluentBrowseLabel(const DRAWITEMSTRUCT* item)
{
    const RECT target = item->rcItem;
    const int width = target.right - target.left, height = target.bottom - target.top;
    if (width <= 0 || height <= 0) return;

    const HDC buffer = CreateCompatibleDC(item->hDC);
    const HBITMAP bitmap = buffer ? CreateCompatibleBitmap(item->hDC, width, height) : nullptr;
    const HGDIOBJ previous = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    const bool buffered = previous && previous != HGDI_ERROR;
    const HDC dc = buffered ? buffer : item->hDC;
    const RECT bounds = buffered ? RECT{ 0, 0, width, height } : target;
    const auto highlight = GetFluentHighlight(false);
    const COLORREF fill = !g_fluent.highContrast && g_fluent.paper == RGB(250,251,252)
        ? RGB(231,228,224) : highlight.fill;
    FillFluentRect(dc, bounds, g_fluent.panel);
    FillFluentShape(dc, bounds, fill, FluentPx(kFluentBrowseControlRadius));

    RECT text = bounds;
    InflateRect(&text, -FluentPx(8), 0);
    const int iconSize = (std::min)(height, FluentPx(kFluentBrowseIconSize));
    const HICON icon = item->CtlID == IDC_FOLDER_LABEL ? g_hFluentFolderIcon : g_hFluentPlaylistIcon;
    if (icon && text.right - text.left >= iconSize) {
        DrawIconEx(dc, text.left, text.top + (height - iconSize) / 2, icon, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        text.left += iconSize + FluentPx(8);
    }
    const int capacity = GetWindowTextLengthW(item->hwndItem) + 1;
    std::wstring label(capacity, L'\0');
    GetWindowTextW(item->hwndItem, label.data(), capacity);
    DrawFluentText(dc, text, label.c_str(), g_hFluentListHeadingFont, highlight.ink);

    if (buffered) {
        BitBlt(item->hDC, target.left, target.top, width, height, buffer, 0, 0, SRCCOPY);
        SelectObject(buffer, previous);
    }
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
}

static void DrawFluentStatusBar(const DRAWITEMSTRUCT* item)
{
    const RECT target = item->rcItem;
    const int width = target.right - target.left;
    const int height = target.bottom - target.top;
    if (width <= 0 || height <= 0) return;
    HDC dc = CreateCompatibleDC(item->hDC);
    HBITMAP bitmap = dc ? CreateCompatibleBitmap(item->hDC, width, height) : nullptr;
    if (!bitmap) {
        if (dc) DeleteDC(dc);
        return;
    }
    HGDIOBJ old = SelectObject(dc, bitmap);
    RECT rc = { 0, 0, width, height };
    FillFluentRect(dc, rc, g_fluent.panel);
    FillFluentRect(dc, { 0, 0, width, FluentPx(1) }, g_fluent.line);
    const auto status = GetNowPlayingBarState();
    rc.left += FluentPx(kFluentSidePadding);
    rc.right -= FluentPx(kFluentSidePadding);
    const wchar_t* live = status.live ? Tr("main.live", L"В эфире") : nullptr;
    SIZE labelSize = {};
    SIZE statusSize = {};
    const auto font = SelectObject(dc, hListboxFont ? hListboxFont : GetStockObject(DEFAULT_GUI_FONT));
    if (live) GetTextExtentPoint32W(dc, live, static_cast<int>(wcslen(live)), &labelSize);
    GetTextExtentPoint32W(dc, status.text.c_str(), static_cast<int>(status.text.size()), &statusSize);
    SelectObject(dc, font);

    const int dot = FluentPx(6);
    const int labelOffset = dot + FluentPx(6);
    const int labelWidth = labelOffset + labelSize.cx + FluentPx(2);
    const int liveWidth = labelWidth + FluentPx(10);
    const int availableWidth = rc.right - rc.left;
    const bool showLive = live && liveWidth < availableWidth;
    const int contentWidth = statusSize.cx + (showLive ? liveWidth : 0);
    rc.left += (std::max)(0, (availableWidth - contentWidth) / 2);
    if (showLive) {
        const int y = (rc.top + rc.bottom - dot) / 2;
        FillFluentShape(dc, { rc.left, y, rc.left + dot, y + dot }, g_fluent.accent, (dot + 1) / 2);
        DrawFluentText(dc, { rc.left + labelOffset, rc.top, rc.left + labelWidth, rc.bottom },
            live, hListboxFont, g_fluent.accent);
        rc.left += liveWidth;
    }
    DrawFluentText(dc, rc, status.text.c_str(), hListboxFont, g_fluent.subtle);

    BitBlt(item->hDC, target.left, target.top, width, height, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

static LRESULT CALLBACK FluentSpectrumSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    if (!CompactModeIsActive() && msg == WM_ERASEBKGND) return 1;
    if (!CompactModeIsActive() && msg == WM_PAINT) {
        PAINTSTRUCT paint = {};
        HDC dc = BeginPaint(hwnd, &paint);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        FillFluentRect(dc, rc, g_fluent.paper);
        const COLORREF background = GetShowCQTStyle() == SpectrumStyle::Segments ? RGB(12, 22, 24) : RGB(0, 0, 0);
        FillFluentShape(dc, rc, background, FluentPx(kFluentMediaCornerRadius));
        EndPaint(hwnd, &paint);
        return 0;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, FluentSpectrumSubclassProc, subclassId);
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

static void FillTrayIconData(HWND hWnd, NOTIFYICONDATAW& nid)
{
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hWnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY_ICON;
    nid.hIcon = g_hAppIconSmall ? g_hAppIconSmall : g_hAppIconBig;
    wcscpy_s(nid.szTip, L"IRPffmpeg");
}

static void AddTrayIcon(HWND hWnd)
{
    NOTIFYICONDATAW nid = {};
    FillTrayIconData(hWnd, nid);

    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        g_trayIconAdded = true;
    }
}

static void RemoveTrayIcon(HWND hWnd)
{
    if (!g_trayIconAdded) {
        return;
    }

    NOTIFYICONDATAW nid = {};
    FillTrayIconData(hWnd, nid);
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayIconAdded = false;
}

static void ShowTrayBalloon(HWND hWnd)
{
    if (!g_trayIconAdded) {
        AddTrayIcon(hWnd);
    }

    NOTIFYICONDATAW nid = {};
    FillTrayIconData(hWnd, nid);
    nid.uFlags |= NIF_INFO;
    wcscpy_s(nid.szInfoTitle, Tr("tray.balloon.title", L"IRPffmpeg работает в трее"));
    wcscpy_s(nid.szInfo, Tr("tray.balloon.text", L"Дважды щелкните значок, чтобы вернуть окно. Для выхода используйте меню трея."));
    nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void RestoreMainWindow(HWND hWnd)
{
    if (!hWnd) {
        return;
    }
    g_restoringFromTray = true;
    if (g_isInTray) {
        RemoveTrayIcon(hWnd);
        g_isInTray = false;
    }
    if (g_hTrackToast) {
        ShowWindow(g_hTrackToast, SW_HIDE);
    }
    ShowWindow(hWnd, SW_RESTORE);
    ShowWindow(hWnd, SW_SHOWNORMAL);
    SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetWindowPos(hWnd, HWND_NOTOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(hWnd);
    SetActiveWindow(hWnd);
    SetForegroundWindow(hWnd);

    g_restoringFromTray = false;
    if (!CompactModeIsActive()) redrawCoverImage(hWnd);
}

static void RestoreMainWindowFromTaskbar(HWND hWnd)
{
    if (!hWnd) {
        return;
    }
    g_minimizeToTrayFromCaptionButton = false;
    if (g_isInTray) {
        RestoreMainWindow(hWnd);
        return;
    }

    ShowWindow(hWnd, SW_RESTORE);
    ShowWindow(hWnd, SW_SHOW);
    BringWindowToTop(hWnd);
    SetForegroundWindow(hWnd);
    if (!CompactModeIsActive()) redrawCoverImage(hWnd);
}

static void HideMainWindowToTray(HWND hWnd)
{
    if(!hWnd) {
        return;
    }

    if (IsWindow(hWnd)) {
        SetWindowPos(hWnd, HWND_NOTOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }

    if (!g_trayIconAdded) {
        AddTrayIcon(hWnd);
    }

    ShowWindow(hWnd, SW_HIDE);

    g_isInTray = true;

    if (!g_trayHideBalloonShown) {
        ShowTrayBalloon(hWnd);
        g_trayHideBalloonShown = true;
    }
}

static void RequestApplicationExit(HWND hWnd)
{
    g_isReallyExiting = true;
    g_isInTray = false;
    RemoveTrayIcon(hWnd);
    if (g_hTrackToast) {
        DestroyWindow(g_hTrackToast);
        g_hTrackToast = nullptr;
    }
    SendMessageW(hWnd, WM_DESTROY, 0, 0);
}

static void ShowTrayContextMenu(HWND hWnd, const POINT* anchorPoint = nullptr)
{
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    AppendMenuW(hMenu, MF_STRING, IDM_TRAY_RESTORE, Tr("tray.restore", L"Открыть IRPffmpeg"));
    HBITMAP hOpenIcon = CreateMenuGlyphBitmap(hWnd, L"\uE8A7");
    SetMenuItemBitmapByCommand(hMenu, IDM_TRAY_RESTORE, hOpenIcon);

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    const bool isPlaying = IsCompactModePlaybackRunning();
    const bool fileControls = g_localMode || (!isPlaying && IsBrowsingLocalFiles(hWnd));
    AppendMenuW(hMenu, MF_STRING, IDC_BUTTON_PP, isPlaying ? Tr("tray.stop", L"Остановить") : Tr("tray.play", L"Воспроизвести"));
    HBITMAP hPlayIcon = CreateMenuGlyphBitmap(hWnd, isPlaying ? L"\uE769" : L"\uE768");
    SetMenuItemBitmapByCommand(hMenu, IDC_BUTTON_PP, hPlayIcon);

    AppendMenuW(hMenu, MF_STRING, IDC_BUTTON_REV, fileControls ?
        Tr("tooltip.local_previous", L"Предыдущий файл") : Tr("tray.prev", L"Предыдущая станция"));
    HBITMAP hPrevIcon = CreateMenuGlyphBitmap(hWnd, L"\uE892");
    SetMenuItemBitmapByCommand(hMenu, IDC_BUTTON_REV, hPrevIcon);

    AppendMenuW(hMenu, MF_STRING, IDC_BUTTON_FORV, fileControls ?
        Tr("tooltip.local_next", L"Следующий файл") : Tr("tray.next", L"Следующая станция"));
    HBITMAP hNextIcon = CreateMenuGlyphBitmap(hWnd, L"\uE893");
    SetMenuItemBitmapByCommand(hMenu, IDC_BUTTON_FORV, hNextIcon);

    AppendMenuW(hMenu, MF_STRING, IDC_BUTTON_PREVIOUS_STATION, g_localMode ?
        Tr("tooltip.local_return", L"Вернуться к ранее проигранному файлу") :
        Tr("tray.previous", L"Вернуться к прошлой станции"));
    HBITMAP hBackIcon = CreateMenuGlyphBitmap(hWnd, L"\uE72B");
    SetMenuItemBitmapByCommand(hMenu, IDC_BUTTON_PREVIOUS_STATION, hBackIcon);

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING, IDC_ST_SETTING, Tr("tray.settings", L"Настройки"));
    HBITMAP hSettingsIcon = CreateMenuGlyphBitmap(hWnd, L"\uE713");
    SetMenuItemBitmapByCommand(hMenu, IDC_ST_SETTING, hSettingsIcon);

    AppendMenuW(hMenu, MF_STRING, IDM_ABOUT, Tr("tray.about", L"О программе"));
    HBITMAP hAboutIcon = CreateMenuGlyphBitmap(hWnd, L"\uE946");
    SetMenuItemBitmapByCommand(hMenu, IDM_ABOUT, hAboutIcon);

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, Tr("tray.exit", L"Выход"));
    HBITMAP hExitIcon = CreateMenuGlyphBitmap(hWnd, L"\uE8BB");
    SetMenuItemBitmapByCommand(hMenu, IDM_EXIT, hExitIcon);

    SetMenuDefaultItem(hMenu, IDM_TRAY_RESTORE, FALSE);

    POINT pt = {};
    if (anchorPoint) {
        pt = *anchorPoint;
    }
    else {
        GetCursorPos(&pt);
    }
    SetForegroundWindow(hWnd);
    UINT command = TrackPopupMenu(hMenu,
        TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN | TPM_RETURNCMD,
        pt.x, pt.y, 0, hWnd, nullptr);
    if (command != 0) {
        SendMessageW(hWnd, WM_COMMAND, MAKEWPARAM(command, 0), 0);
    }
    PostMessageW(hWnd, WM_NULL, 0, 0);

    DestroyMenu(hMenu);

    if (hOpenIcon) DeleteObject(hOpenIcon);
    if (hPlayIcon) DeleteObject(hPlayIcon);
    if (hPrevIcon) DeleteObject(hPrevIcon);
    if (hNextIcon) DeleteObject(hNextIcon);
    if (hBackIcon) DeleteObject(hBackIcon);
    if (hSettingsIcon) DeleteObject(hSettingsIcon);
    if (hAboutIcon) DeleteObject(hAboutIcon);
    if (hExitIcon) DeleteObject(hExitIcon);
}

static void ShowCompactContextMenu(HWND hDlg, POINT pt)
{
    ShowTrayContextMenu(hDlg, &pt);
}

static void RestoreNormalWindowForMenuCommand(HWND hDlg)
{
    if (CompactModeIsActive()) {
        CompactModeExit(hDlg);
    }
    else {
        RestoreMainWindow(hDlg);
    }
}

INT_PTR CALLBACK AboutDialogProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
    UNREFERENCED_PARAMETER(lParam);

    switch (message)
    {
    case WM_INITDIALOG:
    {
        SendMessageW(hDlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(g_hAppIconBig));
        SendMessageW(hDlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(g_hAppIconSmall));

        HWND hTooltip = CreateTooltipWindow(hDlg);
        AddTooltip(hTooltip, hDlg, GetDlgItem(hDlg, IDOK), Tr("tooltip.about.ok", L"Закрыть окно информации о программе"));
        return (INT_PTR)TRUE;
    }

    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
            EndDialog(hDlg, LOWORD(wParam));
            return (INT_PTR)TRUE;
        }
        break;

    case WM_NOTIFY:
    {
        LPNMHDR hdr = reinterpret_cast<LPNMHDR>(lParam);
        if (hdr && hdr->idFrom == IDC_ABOUT_GITHUB &&
            (hdr->code == NM_CLICK || hdr->code == NM_RETURN)) {
            const NMLINK* link = reinterpret_cast<const NMLINK*>(lParam);
            ShellExecuteW(hDlg, L"open", link->item.szUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return (INT_PTR)TRUE;
        }
        break;
    }
    }

    return (INT_PTR)FALSE;
}

static std::wstring TrimWide(std::wstring value)
{
    value.erase(value.begin(),
        std::find_if(value.begin(), value.end(), [](wchar_t ch) { return !std::iswspace(ch); }));
    value.erase(
        std::find_if(value.rbegin(), value.rend(), [](wchar_t ch) { return !std::iswspace(ch); }).base(),
        value.end());
    return value;
}

static std::wstring GetWindowTextString(HWND hWnd)
{
    const int len = GetWindowTextLengthW(hWnd);
    if (len <= 0) {
        return std::wstring();
    }

    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hWnd, &text[0], len + 1);
    text.resize(static_cast<size_t>(len));
    return text;
}

static bool IsSupportedPlaylistUrlW(const std::wstring& url)
{
    if (url.empty()) return false;

    const size_t colon = url.find(L':');
    if (colon == std::wstring::npos || colon == 0) return false;

    std::wstring scheme = url.substr(0, colon);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });

    static const wchar_t* kSchemes[] = {
        L"http", L"https", L"mms", L"mmsh", L"mmst", L"rtsp", L"icy"
    };

    bool supported = false;
    for (const wchar_t* allowed : kSchemes) {
        if (scheme == allowed) {
            supported = true;
            break;
        }
    }
    if (!supported) return false;

    if (url.size() <= colon + 3) return false;
    if (url.compare(colon + 1, 2, L"//") != 0) return false;

    const std::wstring remainder = url.substr(colon + 3);
    if (remainder.empty()) return false;
    if (remainder[0] == L'/' || remainder[0] == L'.') return false;

    for (wchar_t ch : url) {
        if (std::iswcntrl(ch) || std::iswspace(ch)) {
            return false;
        }
    }

    return true;
}

static bool ValidateNewStationInput(HWND hDlg, HWND hNameEdit, HWND hUrlEdit, PlaylistItem& item)
{
    std::wstring name = TrimWide(GetWindowTextString(hNameEdit));
    std::wstring url = TrimWide(GetWindowTextString(hUrlEdit));

    if (name.empty()) {
        MessageBoxW(hDlg, Tr("add.msg.enter_name", L"Введите название станции."), Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONWARNING);
        SetFocus(hNameEdit);
        return false;
    }
    if (name.find_first_of(L"\r\n") != std::wstring::npos ||
        url.find_first_of(L"\r\n") != std::wstring::npos) {
        MessageBoxW(hDlg, Tr("add.msg.one_line", L"Название и URL должны быть записаны в одну строку."), Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONWARNING);
        return false;
    }
    if (url.empty()) {
        MessageBoxW(hDlg, Tr("add.msg.enter_url", L"Введите интернет адрес станции."), Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONWARNING);
        SetFocus(hUrlEdit);
        return false;
    }
    if (!IsSupportedPlaylistUrlW(url)) {
        MessageBoxW(hDlg,
            Tr("add.msg.invalid_supported_url", L"Некорректный URL. Поддерживаются адреса вида http://, https://, icy://, mms:// или rtsp:// без пробелов."),
            Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONWARNING);
        SetFocus(hUrlEdit);
        return false;
    }

    for (const PlaylistItem& existing : ViewedStations()) {
        if (TrimWide(existing.url) == url) {
            MessageBoxW(hDlg, Tr("add.msg.duplicate_url", L"Станция с таким URL уже есть в плейлисте."), Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONWARNING);
            SetFocus(hUrlEdit);
            return false;
        }
    }

    item.name = std::move(name);
    item.url = std::move(url);
    return true;
}

struct AddStationDialogState {
    bool accepted = false;
    bool done = false;
    PlaylistItem item;
    HWND hNameEdit = nullptr;
    HWND hUrlEdit = nullptr;
    HFONT hFont = nullptr;
    int fontPointSize = 10;
};

static constexpr int kAddStationDialogFontPt = 10;

static LRESULT CALLBACK AddStationDialogProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* state = reinterpret_cast<AddStationDialogState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE:
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<AddStationDialogState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

        HDC fontDc = GetDC(hWnd);
        const int dpiY = fontDc ? GetDeviceCaps(fontDc, LOGPIXELSY) : 96;
        if (fontDc) {
            ReleaseDC(hWnd, fontDc);
        }
        const int fontHeight = -MulDiv(state->fontPointSize, dpiY, 72);
        state->hFont = CreateFontW(fontHeight, 0, 0, 0, FW_NORMAL,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        HFONT hFont = state->hFont ? state->hFont : (HFONT)GetStockObject(DEFAULT_GUI_FONT);

        HWND hLabelName = CreateWindowExW(0, L"STATIC", Tr("add.name_label", L"Название станции:"),
            WS_CHILD | WS_VISIBLE, 16, 18, 128, 20, hWnd, nullptr, GetModuleHandle(NULL), nullptr);
        HWND hLabelUrl = CreateWindowExW(0, L"STATIC", Tr("add.url_label", L"URL - адрес:"),
            WS_CHILD | WS_VISIBLE, 16, 56, 128, 20, hWnd, nullptr, GetModuleHandle(NULL), nullptr);

        state->hNameEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            150, 16, 292, 24, hWnd, (HMENU)IDC_EDIT_ADD_STATION_NAME, GetModuleHandle(NULL), nullptr);
        state->hUrlEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            150, 54, 292, 24, hWnd, (HMENU)IDC_EDIT_ADD_STATION_URL, GetModuleHandle(NULL), nullptr);

        HWND hOk = CreateWindowExW(0, L"BUTTON", Tr("common.ok", L"OK"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            262, 104, 82, 28, hWnd, (HMENU)IDOK, GetModuleHandle(NULL), nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", Tr("common.cancel", L"Отмена"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            360, 104, 82, 28, hWnd, (HMENU)IDCANCEL, GetModuleHandle(NULL), nullptr);

        HWND controls[] = { hLabelName, hLabelUrl, state->hNameEdit, state->hUrlEdit, hOk, hCancel };
        for (HWND hCtl : controls) {
            if (hCtl) SendMessageW(hCtl, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        HWND hTooltip = CreateTooltipWindow(hWnd);
        AddTooltip(hTooltip, hWnd, hOk, Tr("tooltip.add.ok", L"Добавить станцию в список"));
        AddTooltip(hTooltip, hWnd, hCancel, Tr("tooltip.add.cancel", L"Закрыть окно без добавления станции"));

        SendMessageW(state->hNameEdit, EM_LIMITTEXT, 256, 0);
        SendMessageW(state->hUrlEdit, EM_LIMITTEXT, 2048, 0);
        SetFocus(state->hNameEdit);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDOK:
            if (state && ValidateNewStationInput(hWnd, state->hNameEdit, state->hUrlEdit, state->item)) {
                state->accepted = true;
                state->done = true;
                ShowWindow(hWnd, SW_HIDE);
            }
            return 0;
        case IDCANCEL:
            if (state) {
                state->done = true;
            }
            ShowWindow(hWnd, SW_HIDE);
            return 0;
        }
        break;
    case WM_CLOSE:
        if (state) {
            state->done = true;
        }
        ShowWindow(hWnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        if (state && state->hFont) {
            DeleteObject(state->hFont);
            state->hFont = nullptr;
        }
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static bool ShowAddStationDialog(HWND hOwner, PlaylistItem& item)
{
    const wchar_t kClassName[] = L"IRPFFmpegAddStationDialog";
    static bool registered = false;

    HINSTANCE hInst = GetModuleHandle(NULL);
    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = AddStationDialogProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = kClassName;
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            MessageBoxW(hOwner, Tr("add.msg.create_failed", L"Не удалось создать форму добавления станции."), Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONERROR);
            return false;
        }
        registered = true;
    }

    RECT ownerRc = {};
    GetWindowRect(hOwner, &ownerRc);
    const int width = 480;
    const int height = 175;
    const int x = ownerRc.left + ((ownerRc.right - ownerRc.left) - width) / 2;
    const int y = ownerRc.top + ((ownerRc.bottom - ownerRc.top) - height) / 2;

    AddStationDialogState state;
    state.fontPointSize = kAddStationDialogFontPt;
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        kClassName,
        Tr("add.title", L"Добавить станцию"),
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, width, height,
        hOwner,
        nullptr,
        hInst,
        &state);

    if (!hDlg) {
        MessageBoxW(hOwner, Tr("add.msg.open_failed", L"Не удалось открыть форму добавления станции."), Tr("add.title", L"Добавить станцию"), MB_OK | MB_ICONERROR);
        return false;
    }

    EnableWindow(hOwner, FALSE);
    ShowWindow(hDlg, SW_SHOW);
    UpdateWindow(hDlg);

    MSG msg = {};
    while (!state.done && IsWindow(hDlg)) {
        BOOL result = GetMessageW(&msg, nullptr, 0, 0);
        if (result <= 0) {
            if (result == 0) {
                PostQuitMessage((int)msg.wParam);
            }
            break;
        }

        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(hOwner, TRUE);
    SetActiveWindow(hOwner);
    if (IsWindow(hDlg)) {
        DestroyWindow(hDlg);
    }

    if (state.accepted) {
        item = std::move(state.item);
        return true;
    }
    return false;
}

struct EditStationNameDialogState {
    bool accepted = false;
    bool done = false;
    std::wstring name;
    std::wstring url;
    std::wstring logo;
    HWND hNameEdit = nullptr;
    HWND hLogoEdit = nullptr;
    HFONT hFont = nullptr;
    int fontPointSize = 10;
};

static bool ValidateStationNameInput(HWND hDlg, HWND hNameEdit, std::wstring& outName)
{
    std::wstring name = TrimWide(GetWindowTextString(hNameEdit));
    if (name.empty()) {
        MessageBoxW(hDlg, Tr("edit_station.msg.enter_name", L"Введите название станции."), Tr("edit_station.title", L"Изменить название станции"), MB_OK | MB_ICONWARNING);
        SetFocus(hNameEdit);
        return false;
    }
    if (name.find_first_of(L"\r\n") != std::wstring::npos) {
        MessageBoxW(hDlg, Tr("edit_station.msg.one_line", L"Название станции должно быть записано в одну строку."), Tr("edit_station.title", L"Изменить название станции"), MB_OK | MB_ICONWARNING);
        SetFocus(hNameEdit);
        return false;
    }
    if (name.size() > 128) {
        MessageBoxW(hDlg, Tr("edit_station.msg.too_long", L"Название станции не должно быть длиннее 128 символов."), Tr("edit_station.title", L"Изменить название станции"), MB_OK | MB_ICONWARNING);
        SetFocus(hNameEdit);
        return false;
    }

    outName = std::move(name);
    return true;
}

static LRESULT CALLBACK EditStationNameDialogProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* state = reinterpret_cast<EditStationNameDialogState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE:
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<EditStationNameDialogState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

        HDC fontDc = GetDC(hWnd);
        const int dpiY = fontDc ? GetDeviceCaps(fontDc, LOGPIXELSY) : 96;
        if (fontDc) {
            ReleaseDC(hWnd, fontDc);
        }
        const int fontHeight = -MulDiv(state->fontPointSize, dpiY, 72);
        state->hFont = CreateFontW(fontHeight, 0, 0, 0, FW_NORMAL,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        HFONT hFont = state->hFont ? state->hFont : (HFONT)GetStockObject(DEFAULT_GUI_FONT);

        HWND hLabelName = CreateWindowExW(0, L"STATIC", Tr("add.name_label", L"Название станции:"),
            WS_CHILD | WS_VISIBLE, 16, 22, 128, 20, hWnd, nullptr, GetModuleHandle(NULL), nullptr);

        state->hNameEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", state->name.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            150, 20, 292, 24, hWnd, (HMENU)IDC_EDIT_ADD_STATION_NAME, GetModuleHandle(NULL), nullptr);

        HWND hLabelUrl = CreateWindowExW(0, L"STATIC", Tr("add.url_label", L"URL:"),
            WS_CHILD | WS_VISIBLE, 16, 56, 128, 20, hWnd, nullptr, GetModuleHandle(NULL), nullptr);
        HWND hUrl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", state->url.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_READONLY,
            150, 54, 292, 24, hWnd, (HMENU)IDC_EDIT_ADD_STATION_URL, GetModuleHandle(NULL), nullptr);

        HWND hLabelLogo = CreateWindowExW(0, L"STATIC", Tr("station.logo", L"Логотип:"),
            WS_CHILD | WS_VISIBLE, 16, 90, 128, 20, hWnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        state->hLogoEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", state->logo.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            150, 88, 292, 24, hWnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(state->hLogoEdit, EM_SETLIMITTEXT, 2048, 0);
        SendMessageW(state->hLogoEdit, EM_SETCUEBANNER, FALSE,
            reinterpret_cast<LPARAM>(Tr("station.logo.source", L"URL или путь к файлу")));

        HWND hOk = CreateWindowExW(0, L"BUTTON", Tr("common.ok", L"OK"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            262, 126, 82, 28, hWnd, (HMENU)IDOK, GetModuleHandle(NULL), nullptr);
        HWND hCancel = CreateWindowExW(0, L"BUTTON", Tr("common.cancel", L"Отмена"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            360, 126, 82, 28, hWnd, (HMENU)IDCANCEL, GetModuleHandle(NULL), nullptr);

        HWND controls[] = { hLabelName, state->hNameEdit, hLabelUrl, hUrl, hLabelLogo, state->hLogoEdit, hOk, hCancel };
        for (HWND hCtl : controls) {
            if (hCtl) SendMessageW(hCtl, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        HWND hTooltip = CreateTooltipWindow(hWnd);
        AddTooltip(hTooltip, hWnd, hOk, Tr("tooltip.add.ok", L"Добавить станцию в список"));
        AddTooltip(hTooltip, hWnd, hCancel, Tr("tooltip.add.cancel", L"Закрыть окно без добавления станции"));

        SendMessageW(state->hNameEdit, EM_LIMITTEXT, 128, 0);
        SendMessageW(state->hNameEdit, EM_SETSEL, 0, -1);
        SetFocus(state->hNameEdit);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDOK:
            if (state && ValidateStationNameInput(hWnd, state->hNameEdit, state->name)) {
                const std::wstring logo = TrimWide(GetWindowTextString(state->hLogoEdit));
                if (logo.find_first_of(L"\"\r\n") != std::wstring::npos) {
                    MessageBoxW(hWnd, Tr("station.logo.invalid", L"Укажите URL или путь без кавычек."),
                        Tr("main.station_properties", L"Свойства станции"), MB_OK | MB_ICONWARNING);
                    SetFocus(state->hLogoEdit);
                    return 0;
                }
                state->logo = logo;
                state->accepted = true;
                state->done = true;
                ShowWindow(hWnd, SW_HIDE);
            }
            return 0;
        case IDCANCEL:
            if (state) {
                state->done = true;
            }
            ShowWindow(hWnd, SW_HIDE);
            return 0;
        }
        break;
    case WM_CLOSE:
        if (state) {
            state->done = true;
        }
        ShowWindow(hWnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        if (state && state->hFont) {
            DeleteObject(state->hFont);
            state->hFont = nullptr;
        }
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static bool ShowEditStationNameDialog(HWND hOwner, std::wstring& name, const std::wstring& url, std::wstring& logo)
{
    const wchar_t kClassName[] = L"IRPFFmpegEditStationNameDialog";
    static bool registered = false;

    HINSTANCE hInst = GetModuleHandle(NULL);
    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = EditStationNameDialogProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = kClassName;
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            MessageBoxW(hOwner, Tr("edit_station.msg.create_failed", L"Не удалось создать форму изменения станции."), Tr("edit_station.title", L"Изменить название станции"), MB_OK | MB_ICONERROR);
            return false;
        }
        registered = true;
    }

    RECT ownerRc = {};
    GetWindowRect(hOwner, &ownerRc);
    const int width = 480;
    const int height = 199;
    const int x = ownerRc.left + ((ownerRc.right - ownerRc.left) - width) / 2;
    const int y = ownerRc.top + ((ownerRc.bottom - ownerRc.top) - height) / 2;

    EditStationNameDialogState state;
    state.fontPointSize = kAddStationDialogFontPt;
    state.name = name;
    state.url = url;
    state.logo = logo;

    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        kClassName,
        Tr("main.station_properties", L"Свойства станции"),
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, width, height,
        hOwner,
        nullptr,
        hInst,
        &state);

    if (!hDlg) {
        MessageBoxW(hOwner, Tr("edit_station.msg.open_failed", L"Не удалось открыть форму изменения станции."), Tr("edit_station.title", L"Изменить название станции"), MB_OK | MB_ICONERROR);
        return false;
    }

    EnableWindow(hOwner, FALSE);
    ShowWindow(hDlg, SW_SHOW);
    UpdateWindow(hDlg);

    MSG msg = {};
    while (!state.done && IsWindow(hDlg)) {
        BOOL result = GetMessageW(&msg, nullptr, 0, 0);
        if (result <= 0) {
            if (result == 0) {
                PostQuitMessage((int)msg.wParam);
            }
            break;
        }

        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(hOwner, TRUE);
    SetActiveWindow(hOwner);
    if (IsWindow(hDlg)) {
        DestroyWindow(hDlg);
    }

    if (state.accepted) {
        name = std::move(state.name);
        logo = std::move(state.logo);
        return true;
    }
    return false;
}

static bool SaveViewedPlaylist(HWND hDlg, const std::vector<PlaylistItem>& stations)
{
    if (SavePlaylistToM3U(g_openStationPlaylist, stations)) return true;
    MessageBoxW(hDlg, Tr("playlists.save_error", L"Плейлист не сохранён. Проверьте доступ к файлу или обновите список."),
        MAIN_WINDOW_TITLE, MB_OK | MB_ICONERROR);
    return false;
}

static bool AddStationToPlaylist(HWND hDlg)
{
    auto* entry = FindRadioPlaylist(g_openStationPlaylist);
    if (!entry || !entry->loaded || entry->loading) return false;
    auto& playlist = entry->stations;
    PlaylistItem item;
    if (!ShowAddStationDialog(hDlg, item)) {
        return false;
    }

    HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
    if (!hListView) {
        return false;
    }

    std::vector<PlaylistItem> updatedPlaylist = playlist;
    updatedPlaylist.push_back(item);

    if (!SaveViewedPlaylist(hDlg, updatedPlaylist)) {
        return false;
    }

    playlist.swap(updatedPlaylist);

    const int index = ListView_GetItemCount(hListView);
    LVITEMW lvi = {};
    lvi.mask = LVIF_TEXT;
    lvi.iItem = index;
    std::wstring displayName = playlist[index].name;
    lvi.pszText = const_cast<LPWSTR>(displayName.c_str());
    ListView_InsertItem(hListView, &lvi);

    ListView_SetItemState(hListView, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_SetSelectionMark(hListView, index);
    ListView_EnsureVisible(hListView, index, FALSE);

    entry->selectedUrl = item.url;
    SaveAppSettings();
    return true;
}

static bool DeleteStationFromPlaylist(HWND hDlg, int index)
{
    auto* entry = FindRadioPlaylist(g_openStationPlaylist);
    if (!entry || !entry->loaded || entry->loading) return false;
    auto& playlist = entry->stations;
    if (index < 0 || index >= static_cast<int>(playlist.size())) {
        return false;
    }

    HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
    if (!hListView) {
        return false;
    }

    const auto removedUrl = playlist[index].url;
    const bool deletingCurrentStation = index == ViewedPlayingRow();
    const bool stepAfterDelete = deletingCurrentStation && !g_localMode && running.load();
    std::vector<PlaylistItem> updatedPlaylist = playlist;
    updatedPlaylist.erase(updatedPlaylist.begin() + index);
    if (!SaveViewedPlaylist(hDlg, updatedPlaylist)) return false;

    if (stepAfterDelete) {
        StopRecording();
        if (HWND hRec = GetDlgItem(hDlg, IDC_BUTTON_REC)) {
            InvalidateRect(hRec, nullptr, FALSE);
        }

        StopPlaybackAsync();
    }

    if (deletingCurrentStation) {
        UpdatePlayingIndicator(index, -1);
        g_activeRadio = {};
        g_activeRadioFallback = {};
    }

    if (SameLocalPath(g_previousRadio.playlistPath, g_openStationPlaylist) && g_previousRadio.url == removedUrl) {
        g_previousRadio = {};
    }

    playlist.swap(updatedPlaylist);
    ListView_DeleteItem(hListView, index);
    InvalidateNowPlayingBar(hDlg);

    const int count = ListView_GetItemCount(hListView);
    int selectIndex = -1;
    if (count > 0) {
        selectIndex = (index < count) ? index : (count - 1);
        ListView_SetItemState(hListView, selectIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_SetSelectionMark(hListView, selectIndex);
    }

    entry->selectedUrl = selectIndex >= 0 ? playlist[selectIndex].url : std::wstring{};
    if (stepAfterDelete && selectIndex >= 0) {
        PlayAtIndex(selectIndex);
    }

    SaveAppSettings();

    return true;
}

static bool SaveStationFromPlaylist(HWND hDlg, int index)
{
    auto* entry = FindRadioPlaylist(g_openStationPlaylist);
    if (!entry || !entry->loaded || entry->loading) return false;
    auto& playlist = entry->stations;
    if (index < 0 || index >= static_cast<int>(playlist.size())) {
        return false;
    }

    std::wstring stationName = GetPlaylistDisplayName(playlist[index]);
    stationName = TrimWide(stationName);
    if (stationName.empty()) {
        return false;
    }

    PlaylistItem oldItem = playlist[index];
    playlist[index].name = stationName;
    playlist[index].name_icy.clear();
    playlist[index].disable_name_icy = true;

    if (!SaveViewedPlaylist(hDlg, playlist)) {
        playlist[index] = std::move(oldItem);
        return false;
    }

    SaveAppSettings();

    HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
    if (hListView) {
        ListView_SetItemText(hListView, index, 0, const_cast<LPWSTR>(stationName.c_str()));
    }

    InvalidateNowPlayingBar(hDlg);
    return true;
}

static bool EditStationNameInPlaylist(HWND hDlg, int index)
{
    auto* entry = FindRadioPlaylist(g_openStationPlaylist);
    if (!entry || !entry->loaded || entry->loading) return false;
    auto& playlist = entry->stations;
    if (index < 0 || index >= static_cast<int>(playlist.size())) {
        return false;
    }

    std::wstring stationName = playlist[index].name;
    std::wstring logo = playlist[index].logo;
    if (!ShowEditStationNameDialog(hDlg, stationName, playlist[index].url, logo)) {
        return false;
    }

    PlaylistItem oldItem = playlist[index];
    playlist[index].name = stationName;
    playlist[index].logo = std::move(logo);
    playlist[index].name_icy.clear();
    playlist[index].disable_name_icy = true;

    if (!SaveViewedPlaylist(hDlg, playlist)) {
        playlist[index] = std::move(oldItem);
        return false;
    }

    SaveAppSettings();

    HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
    if (hListView) {
        if (!playlist[index].logo.empty()) g_stationLogos.erase(playlist[index].logo);
        ListView_SetItemText(hListView, index, 0, const_cast<LPWSTR>(stationName.c_str()));
        InvalidateStationRow(hListView, index);
    }

    InvalidateNowPlayingBar(hDlg);
    return true;
}

static void FillListViewFromPlaylist(HWND hListView)
{
    if (!hListView) return;
    const auto& playlist = ViewedStations();

    // Отключаем перерисовку, чтобы избежать мерцания при вставке множества элементов
    const bool visible = (GetWindowLongPtrW(hListView, GWL_STYLE) & WS_VISIBLE) != 0;
    if (visible) SendMessageW(hListView, WM_SETREDRAW, FALSE, 0);

    // Очистим и заполним
    ListView_DeleteAllItems(hListView);

    LVITEM lvi = {};
    lvi.mask = LVIF_TEXT;

    for (int i = 0; i < static_cast<int>(playlist.size()); ++i) {
        lvi.iItem = i;
        const std::wstring& displayName = playlist[i].name.empty() ? playlist[i].url : playlist[i].name;
        lvi.pszText = const_cast<LPWSTR>(displayName.c_str());
        ListView_InsertItem(hListView, &lvi);
    }

    if (visible) SendMessageW(hListView, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(hListView, nullptr, FALSE);
}

static void PreserveStationStateByUrl(const std::vector<PlaylistItem>& sourcePlaylist,
    std::vector<PlaylistItem>& targetPlaylist)
{
    std::unordered_map<std::wstring_view, const PlaylistItem*> byUrl;
    byUrl.reserve(sourcePlaylist.size());
    for (const auto& source : sourcePlaylist) {
        if (!source.url.empty()) byUrl.try_emplace(source.url, &source);
    }
    for (PlaylistItem& target : targetPlaylist) {
        if (const auto source = byUrl.find(target.url); source != byUrl.end()) {
            target.disable_name_icy = source->second->disable_name_icy;
            target.lastTrack = source->second->lastTrack;
            if (!target.disable_name_icy) target.name_icy = source->second->name_icy;
        }
    }
}

static bool IsRegisteredPlaylist(const std::wstring& path)
{
    return std::any_of(g_stationPlaylistPaths.begin(), g_stationPlaylistPaths.end(),
        [&](const auto& registered) { return SameLocalPath(registered, path); });
}

static void QueuePlaylistNameResolution(const std::wstring& path, const RadioPlaylist& entry)
{
    std::lock_guard lock(g_playlistNameMutex);
    auto& jobs = g_playlistNameJobs;
    jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](const auto& job) {
        return SameLocalPath(job.path, path);
    }), jobs.end());
    for (const auto& station : entry.stations) {
        if (!station.url.empty() && (station.name.empty() || station.name == station.url)) {
            jobs.push_back({ path, station.url, {}, entry.revision });
        }
    }
    if (jobs.empty()) return;
    if (!g_playlistNameResolveThread.joinable()) {
        g_playlistNameResolveThread = std::thread([] {
            for (;;) {
                PlaylistNameResolvedPayload job;
                {
                    std::unique_lock lock(g_playlistNameMutex);
                    g_playlistNameWake.wait(lock, [] { return g_playlistNamesStopping || !g_playlistNameJobs.empty(); });
                    if (g_playlistNamesStopping) return;
                    job = std::move(g_playlistNameJobs.front());
                    g_playlistNameJobs.pop_front();
                }
                job.name = ResolveStationNameFromUrl(job.url);
                if (job.name.empty()) continue;
                std::lock_guard lock(g_playlistNameMutex);
                if (g_playlistNamesStopping) return;
                auto payload = std::make_unique<PlaylistNameResolvedPayload>(std::move(job));
                if (PostMessageW(g_hMainWnd, WM_APP_PLAYLIST_NAME_RESOLVED, 0,
                        reinterpret_cast<LPARAM>(payload.get()))) payload.release();
            }
        });
    }
    g_playlistNameWake.notify_one();
}

static void RequestStationPlaylistLoad(const std::wstring& path, RadioPlaylist& entry)
{
    std::lock_guard lock(g_stationPlaylistLoadMutex);
    entry.revision = ++g_stationPlaylistRevision;
    entry.loading = true;
    auto& jobs = g_stationPlaylistLoadJobs;
    jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](const auto& job) {
        return SameLocalPath(job.path, path);
    }), jobs.end());
    jobs.push_front({ path, entry.revision });
    if (!g_stationPlaylistLoader.joinable()) {
        g_stationPlaylistLoader = std::thread([] {
            for (;;) {
                PlaylistLoadResult result;
                {
                    std::unique_lock lock(g_stationPlaylistLoadMutex);
                    g_stationPlaylistLoadWake.wait(lock, [] {
                        return g_stationPlaylistLoaderStopping || !g_stationPlaylistLoadJobs.empty();
                    });
                    if (g_stationPlaylistLoaderStopping) return;
                    static_cast<PlaylistLoadRequest&>(result) = std::move(g_stationPlaylistLoadJobs.front());
                    g_stationPlaylistLoadJobs.pop_front();
                }
                BY_HANDLE_FILE_INFORMATION before{};
                result.readable = ReadPlaylistVersion(result.path, before) &&
                    loadPlaylist(result.path, result.stations, result.text) &&
                    ReadPlaylistVersion(result.path, result.version) && SamePlaylistVersion(before, result.version);
                std::lock_guard lock(g_stationPlaylistLoadMutex);
                if (g_stationPlaylistLoaderStopping) return;
                g_stationPlaylistLoadResults.push_back(std::move(result));
                PostMessageW(g_hMainWnd, WM_APP_STATION_PLAYLIST_LOADED, 0, 0);
            }
        });
    }
    g_stationPlaylistLoadWake.notify_one();
}

static void StopStationPlaylistWorkers(HWND hDlg)
{
    {
        std::lock_guard lock(g_stationPlaylistLoadMutex);
        g_stationPlaylistLoaderStopping = true;
    }
    {
        std::lock_guard lock(g_playlistNameMutex);
        g_playlistNamesStopping = true;
    }
    g_stationPlaylistLoadWake.notify_one();
    g_playlistNameWake.notify_one();
    if (g_stationPlaylistLoader.joinable()) g_stationPlaylistLoader.join();
    if (g_playlistNameResolveThread.joinable()) g_playlistNameResolveThread.join();
    MSG message{};
    while (PeekMessageW(&message, hDlg, WM_APP_PLAYLIST_NAME_RESOLVED, WM_APP_PLAYLIST_NAME_RESOLVED, PM_REMOVE)) {
        delete reinterpret_cast<PlaylistNameResolvedPayload*>(message.lParam);
    }
}

static void RebuildViewedStationList(HWND hDlg, bool restoring = false)
{
    const HWND list = GetDlgItem(hDlg, IDC_LIST_URL);
    FillListViewFromPlaylist(list);
    const auto* entry = FindRadioPlaylist(g_openStationPlaylist);
    if (!entry || !entry->loaded) return;
    const int selected = FindStationRow(entry->stations, entry->selectedUrl);
    const int playing = ViewedPlayingRow();
    if (selected >= 0) SelectLocalBrowseRow(list, selected);
    if (playing >= 0 && (!restoring || selected < 0 || playing == selected)) PositionPlayingStation(list, playing);
    RequestStationThumbnails(list);
}

static void OpenStationPlaylist(HWND hDlg, std::wstring path, bool refresh)
{
    g_restoreStationPlaylistPath.clear();
    const auto previousPath = g_openStationPlaylist;
    const HWND list = GetDlgItem(hDlg, IDC_LIST_URL);
    if (auto* previous = FindRadioPlaylist(g_openStationPlaylist); previous && previous->loaded) {
        const int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        if (row >= 0 && row < static_cast<int>(previous->stations.size())) previous->selectedUrl = previous->stations[row].url;
    }
    if (!path.empty() && !IsRegisteredPlaylist(path)) return;
    const bool changed = !SameLocalPath(path, g_openStationPlaylist);
    g_openStationPlaylist = std::move(path);
    if (auto* entry = FindRadioPlaylist(g_openStationPlaylist); entry) {
        if (entry->loaded) g_lastStationPlaylist = g_openStationPlaylist;
        if (!entry->loading && (refresh || !entry->loaded)) RequestStationPlaylistLoad(g_openStationPlaylist, *entry);
    }
    ShowSelectedMainList(hDlg);
    if (changed) RebuildViewedStationList(hDlg);
    else InvalidateRect(list, nullptr, FALSE);
    if (!g_openStationPlaylist.empty()) {
        if (IsWindowVisible(list)) SetFocus(list);
    }
    else {
        const HWND catalog = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
        const auto previous = std::find_if(g_stationPlaylistPaths.begin(), g_stationPlaylistPaths.end(),
            [&](const auto& registered) { return SameLocalPath(registered, previousPath); });
        if (previous != g_stationPlaylistPaths.end()) {
            SelectLocalBrowseRow(catalog, static_cast<int>(previous - g_stationPlaylistPaths.begin()));
        }
        if (IsWindowVisible(catalog)) SetFocus(catalog);
    }
}

static void ActivateStationPlaylistRow(HWND hDlg, int row)
{
    if (row >= 0 && row < static_cast<int>(g_stationPlaylistPaths.size())) {
        OpenStationPlaylist(hDlg, g_stationPlaylistPaths[row]);
    }
}

static void ChooseStationPlaylist(HWND hDlg)
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return;
    std::wstring path;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        const COMDLG_FILTERSPEC filter{ L"M3U (*.m3u)", L"*.m3u" };
        dialog->SetFileTypes(1, &filter);
        dialog->SetTitle(Tr("playlists.add", L"Добавить плейлист"));
        if (SUCCEEDED(dialog->GetOptions(&options)) &&
            SUCCEEDED(dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST |
                FOS_NOCHANGEDIR)) &&
            SUCCEEDED(dialog->Show(hDlg))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item))) {
                PWSTR file = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &file))) {
                    path = NormalizeStationPlaylistPath(file);
                    CoTaskMemFree(file);
                }
                item->Release();
            }
        }
        dialog->Release();
    }
    CoUninitialize();
    if (path.empty()) return;
    if (!IsRegisteredPlaylist(path)) {
        if (g_stationPlaylistPaths.size() >= kMaxStationPlaylists) {
            MessageBoxW(hDlg, Tr("playlists.limit", L"Список плейлистов заполнен."), MAIN_WINDOW_TITLE,
                MB_OK | MB_ICONINFORMATION);
            return;
        }
        g_stationPlaylists.try_emplace(path);
        g_stationPlaylistPaths.push_back(path);
        ListView_SetItemCount(GetDlgItem(hDlg, IDC_PLAYLIST_LIST), static_cast<int>(g_stationPlaylistPaths.size()));
    }
    OpenStationPlaylist(hDlg, path);
    SaveAppSettings();
}

static void ReloadPlaylistFromM3U()
{
    if (!g_openStationPlaylist.empty()) OpenStationPlaylist(g_hMainWnd, g_openStationPlaylist, true);
}

static void SyncStereoWidthPercentFromDialog(HWND hDlg, bool normalizeText)
{
    BOOL translated = FALSE;
    UINT rawValue = GetDlgItemInt(hDlg, IDC_EDIT_STEREO_WIDTH, &translated, FALSE);

    if (translated) {
        g_stereoWidthPercent = (std::max)(0, (std::min)(100, static_cast<int>(rawValue)));
        UpdateLocalPlaybackEffects();
    }

    if (normalizeText) {
        SetDlgItemInt(hDlg, IDC_EDIT_STEREO_WIDTH, static_cast<UINT>(g_stereoWidthPercent), FALSE);
    }
}

INT_PTR CALLBACK SettingsDialogProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
    UNREFERENCED_PARAMETER(lParam);

    switch (message)
    {
    case WM_INITDIALOG:
    {
        HWND hParent = GetParent(hDlg);

        if (hParent != NULL)
        {
            // Получаем размеры родительского окна
            RECT rcParent, rcDlg;
            GetWindowRect(hParent, &rcParent);
            GetWindowRect(hDlg, &rcDlg);

            // Вычисляем координаты для центрирования
            int x = rcParent.left + (rcParent.right - rcParent.left) / 2 -
                (rcDlg.right - rcDlg.left) / 2;
            int y = rcParent.top + (rcParent.bottom - rcParent.top) / 2 -
                (rcDlg.bottom - rcDlg.top) / 2;

            // Перемещаем диалог
            SetWindowPos(hDlg, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        }

        LOGFONT lf = { 0 };
        lf.lfHeight = -MulDiv(12, GetDeviceCaps(GetDC(hDlg), LOGPIXELSY), 72); // ~12pt
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy_s(lf.lfFaceName, L"Segoe UI");

        HFONT hTitleFont = CreateFontIndirectW(&lf);
        if (hTitleFont)
        {
            HWND hTitle = GetDlgItem(hDlg, IDC_SETTINGWND_TITLE);
            if (hTitle)
            {
                SendMessageW(hTitle, WM_SETFONT, (WPARAM)hTitleFont, MAKELPARAM(TRUE, 0));
                // Сохраняем хендл шрифта для удаления при закрытии
                SetPropW(hDlg, L"CustomTitleFont", (HANDLE)hTitleFont);
            }
        }

        ApplySettingsDialogLanguage(hDlg);
        PopulateLanguageCombo(hDlg);

        //начальные состояния чекбоксов
        SendDlgItemMessageW(hDlg, IDC_CHECK_FLAC, BM_SETCHECK, rec_is_flac ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_MP3, BM_SETCHECK, rec_is_flac ? BST_UNCHECKED : BST_CHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_STEREO_WIDTH, BM_SETCHECK, g_enableStereoWidth ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_SPEECH_INTELLIGIBILITY_COMPRESSOR, BM_SETCHECK, g_enableSpeechIntelligibilityCompressor ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_LUFS_GAIN_NORMALIZER, BM_SETCHECK, g_enableLufsGainNormalizer ? BST_CHECKED : BST_UNCHECKED, 0);
        CheckDlgButton(hDlg, IDC_CHECK_LOCAL_PREGAIN, g_enableLocalPreGain ? BST_CHECKED : BST_UNCHECKED);
        SendDlgItemMessageW(hDlg, IDC_CHECK_EXCITER, BM_SETCHECK, g_enableExciter ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_DEEP_BASS, BM_SETCHECK, g_enableDeepBass ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_LIMITER_GAIN_RIDER, BM_SETCHECK, g_enableLimiterGainRider ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_MINIMIZE_TO_TRAY, BM_SETCHECK, g_minimizeToTray ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_SHOW_TRACK_TOAST, BM_SETCHECK, g_showTrackToast ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_COMPACT_ALWAYS_ON_TOP, BM_SETCHECK, g_compactModeAlwaysOnTop ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(hDlg, IDC_CHECK_COMPACT_WITHOUT_SPECTRUM, BM_SETCHECK, g_compactModeWithoutSpectrum ? BST_CHECKED : BST_UNCHECKED, 0);
        SetDlgItemInt(hDlg, IDC_EDIT_STEREO_WIDTH, static_cast<UINT>((std::max)(0, (std::min)(100, g_stereoWidthPercent))), FALSE);

        if (HWND hEditStereo = GetDlgItem(hDlg, IDC_EDIT_STEREO_WIDTH)) {
            // установка стиля ES_NUMBER
            LONG_PTR style = GetWindowLongPtr(hEditStereo, GWL_STYLE);
            SetWindowLongPtr(hEditStereo, GWL_STYLE, style | ES_NUMBER);
            SendMessage(hEditStereo, EM_SETLIMITTEXT, (WPARAM)3, 0); // максимум 3 символа (0..100)
            EnableWindow(hEditStereo, g_enableStereoWidth ? TRUE : FALSE);
        }

        SetupSettingsDialogTooltips(hDlg);

        return (INT_PTR)TRUE;
    }
    case WM_LBUTTONDOWN:
    {
        // Проверяем, кликнули ли в область заголовка (первые 20 пикселей по Y)
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (pt.y < 20)
        {
            ReleaseCapture();
            SendMessage(hDlg, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND:
    {
        WORD id = LOWORD(wParam);
        WORD notif = HIWORD(wParam);

        switch (id)
        {
        case IDC_CHECK_FLAC:
            if (notif == BN_CLICKED)
            {
                // Если чекнули FLAC — ставим rec_is_flac = true и снимаем MP3
                BOOL checked = (SendDlgItemMessageW(hDlg, IDC_CHECK_FLAC, BM_GETCHECK, 0, 0) == BST_CHECKED);
                rec_is_flac = (checked != FALSE);
                SendDlgItemMessageW(hDlg, IDC_CHECK_MP3, BM_SETCHECK, rec_is_flac ? BST_UNCHECKED : BST_CHECKED, 0);
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_MP3:
            if (notif == BN_CLICKED)
            {
                // Если чекнули MP3 — ставим rec_is_flac = false и снимаем FLAC
                BOOL checked = (SendDlgItemMessageW(hDlg, IDC_CHECK_MP3, BM_GETCHECK, 0, 0) == BST_CHECKED);
                rec_is_flac = (checked == FALSE); // если MP3 checked => rec_is_flac = false
                SendDlgItemMessageW(hDlg, IDC_CHECK_FLAC, BM_SETCHECK, rec_is_flac ? BST_CHECKED : BST_UNCHECKED, 0);
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_STEREO_WIDTH:
            if (notif == BN_CLICKED)
            {
                g_enableStereoWidth =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_STEREO_WIDTH, BM_GETCHECK, 0, 0) == BST_CHECKED);
                if (HWND hEditStereo = GetDlgItem(hDlg, IDC_EDIT_STEREO_WIDTH)) {
                    EnableWindow(hEditStereo, g_enableStereoWidth ? TRUE : FALSE);
                }
                SyncStereoWidthPercentFromDialog(hDlg, true);
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_SPEECH_INTELLIGIBILITY_COMPRESSOR:
            if (notif == BN_CLICKED)
            {
                g_enableSpeechIntelligibilityCompressor =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_SPEECH_INTELLIGIBILITY_COMPRESSOR, BM_GETCHECK, 0, 0) == BST_CHECKED);
                UpdateLocalPlaybackEffects();
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_LUFS_GAIN_NORMALIZER:
            if (notif == BN_CLICKED)
            {
                g_enableLufsGainNormalizer =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_LUFS_GAIN_NORMALIZER, BM_GETCHECK, 0, 0) == BST_CHECKED);
                UpdateLocalPlaybackEffects();
                if (!g_enableLufsGainNormalizer) {
                    g_lufsNormalizerStatus.clear();
                    InvalidateNowPlayingBar(g_hMainWnd);
                }
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_LOCAL_PREGAIN:
            if (notif == BN_CLICKED) {
                g_enableLocalPreGain = IsDlgButtonChecked(hDlg, IDC_CHECK_LOCAL_PREGAIN) == BST_CHECKED;
                SetLocalLoudnessEnabled(g_enableLocalPreGain);
                UpdateLocalLoudnessPriority(g_hMainWnd);
            }
            return TRUE;

        case IDC_CHECK_EXCITER:
            if (notif == BN_CLICKED)
            {
                g_enableExciter =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_EXCITER, BM_GETCHECK, 0, 0) == BST_CHECKED);
                UpdateLocalPlaybackEffects();
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_DEEP_BASS:
            if (notif == BN_CLICKED)
            {
                g_enableDeepBass =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_DEEP_BASS, BM_GETCHECK, 0, 0) == BST_CHECKED);
                UpdateLocalPlaybackEffects();
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_LIMITER_GAIN_RIDER:
            if (notif == BN_CLICKED)
            {
                g_enableLimiterGainRider =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_LIMITER_GAIN_RIDER, BM_GETCHECK, 0, 0) == BST_CHECKED);
                UpdateLocalPlaybackEffects();
                if (!g_enableLimiterGainRider) {
                    g_limiterRiderStatus.clear();
                    InvalidateNowPlayingBar(g_hMainWnd);
                }
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_MINIMIZE_TO_TRAY:
            if (notif == BN_CLICKED)
            {
                g_minimizeToTray =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_MINIMIZE_TO_TRAY, BM_GETCHECK, 0, 0) == BST_CHECKED);
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_SHOW_TRACK_TOAST:
            if (notif == BN_CLICKED)
            {
                g_showTrackToast =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_SHOW_TRACK_TOAST, BM_GETCHECK, 0, 0) == BST_CHECKED);
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_COMPACT_ALWAYS_ON_TOP:
            if (notif == BN_CLICKED)
            {
                g_compactModeAlwaysOnTop =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_COMPACT_ALWAYS_ON_TOP, BM_GETCHECK, 0, 0) == BST_CHECKED);
                CompactModeSetAlwaysOnTop(g_hMainWnd, g_compactModeAlwaysOnTop);
            }
            return (INT_PTR)TRUE;

        case IDC_CHECK_COMPACT_WITHOUT_SPECTRUM:
            if (notif == BN_CLICKED)
            {
                g_compactModeWithoutSpectrum =
                    (SendDlgItemMessageW(hDlg, IDC_CHECK_COMPACT_WITHOUT_SPECTRUM, BM_GETCHECK, 0, 0) == BST_CHECKED);
                CompactModeSetWithoutSpectrum(g_hMainWnd, g_compactModeWithoutSpectrum);
            }
            return (INT_PTR)TRUE;

        case IDC_COMBO_SPECTRUM_STYLE:
            if (notif == CBN_SELCHANGE) {
                const LRESULT row = SendDlgItemMessageW(hDlg, IDC_COMBO_SPECTRUM_STYLE, CB_GETCURSEL, 0, 0);
                if (row != CB_ERR) {
                    const LRESULT value = SendDlgItemMessageW(hDlg, IDC_COMBO_SPECTRUM_STYLE, CB_GETITEMDATA, row, 0);
                    if (value == static_cast<LRESULT>(SpectrumStyle::Segments) ||
                        value == static_cast<LRESULT>(SpectrumStyle::Fire)) {
                        SetShowCQTStyle(static_cast<SpectrumStyle>(value));
                        if (g_hStatic) InvalidateRect(g_hStatic, nullptr, FALSE);
                        SaveAppSettings();
                    }
                }
            }
            return (INT_PTR)TRUE;

        case IDC_COMBO_LANGUAGE:
            if (notif == CBN_SELCHANGE)
            {
                HWND hCombo = GetDlgItem(hDlg, IDC_COMBO_LANGUAGE);
                int sel = hCombo ? static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0)) : CB_ERR;
                if (sel != CB_ERR) {
                    LRESULT itemData = SendMessageW(hCombo, CB_GETITEMDATA, sel, 0);
                    const auto& languageOptions = GetAvailableLanguages();
                    if (itemData >= 0 && static_cast<size_t>(itemData) < languageOptions.size()) {
                        if (LoadLanguageById(languageOptions[static_cast<size_t>(itemData)].id)) {
                            SaveAppSettings();
                            ApplySettingsDialogLanguage(hDlg);
                            SetupSettingsDialogTooltips(hDlg);
                            ApplyMainDialogLanguage(g_hMainWnd);
                        }
                    }
                }
            }
            return (INT_PTR)TRUE;

        case IDC_EDIT_STEREO_WIDTH:
            if (notif == EN_CHANGE) {
                SyncStereoWidthPercentFromDialog(hDlg, false);
            }
            else if (notif == EN_KILLFOCUS) {
                SyncStereoWidthPercentFromDialog(hDlg, true);
            }
            return (INT_PTR)TRUE;

        case IDOK:
            SyncStereoWidthPercentFromDialog(hDlg, true);
            EndDialog(hDlg, IDOK);
            return (INT_PTR)TRUE;
            
        case IDCANCEL:
            EndDialog(hDlg, LOWORD(wParam));
            return (INT_PTR)TRUE;
        }
        break;
    }
    case WM_DESTROY:
    {
        // Освобождаем шрифт
        HFONT hFont = (HFONT)GetPropW(hDlg, L"CustomTitleFont");
        if (hFont) DeleteObject(hFont);
        RemovePropW(hDlg, L"CustomTitleFont");
        break;
    }

    default:
        break;
    }

    return (INT_PTR)FALSE;
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPWSTR    lpCmdLine,
    _In_ int       nCmdShow)
{ 
    HANDLE hMutex = CreateMutexW(NULL, FALSE, SINGLE_INSTANCE_MUTEX_NAME);

    if (hMutex == NULL) {
         return 1;
    }

    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // Экземпляр уже запущен — активируем его окно
        HWND hWndExisting = FindWindowW(NULL, MAIN_WINDOW_TITLE);
        if (hWndExisting) {
            if (!PostMessageW(hWndExisting, WM_APP_RESTORE_FROM_SINGLE_INSTANCE, 0, 0)) {
                ShowWindow(hWndExisting, SW_RESTORE);
                SetForegroundWindow(hWndExisting);
            }
        }

        CloseHandle(hMutex);
        return 0;
    }

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    LoadIconMetric(
        hInstance,
        MAKEINTRESOURCEW(IDI_IRPFFMPEG),
        LIM_LARGE,
        &g_hAppIconBig);
    LoadIconMetric(
        hInstance,
        MAKEINTRESOURCEW(IDI_IRPFFMPEG),
        LIM_SMALL,
        &g_hAppIconSmall);
   
    // Инициализация common controls
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_TAB_CLASSES;
    InitCommonControlsEx(&icc);

    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    DialogBox(hInstance, MAKEINTRESOURCE(IDD_MAIN_DIALOG), NULL, DialogProc);

    if (g_hAppIconSmall) {
        DestroyIcon(g_hAppIconSmall);
        g_hAppIconSmall = nullptr;
    }
    if (g_hAppIconBig) {
        DestroyIcon(g_hAppIconBig);
        g_hAppIconBig = nullptr;
    }

    CloseHandle(hMutex);

    return 0;
}

INT_PTR CALLBACK DialogProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
     
    g_hMainWnd = hDlg;

    if (message == g_wmTaskbarCreated && g_wmTaskbarCreated != 0 && g_isInTray) {
        AddTrayIcon(hDlg);
        return (INT_PTR)TRUE;
    }

    switch (message)
    {
    case WM_GETICON:
    {
        HICON hIcon = nullptr;
        if (wParam == ICON_BIG) {
            hIcon = g_hAppIconBig;
        }
        else if (wParam == ICON_SMALL || wParam == ICON_SMALL2) {
            hIcon = g_hAppIconSmall;
        }
        if (hIcon) {
            SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, reinterpret_cast<LONG_PTR>(hIcon));
            return (INT_PTR)TRUE;
        }
        break;
    }

    case WM_QUERYDRAGICON:
        return reinterpret_cast<INT_PTR>(
            g_hAppIconBig ? g_hAppIconBig : g_hAppIconSmall);

    case WM_INITDIALOG: {
        SendMessageW(hDlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(g_hAppIconBig));
        SendMessageW(hDlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(g_hAppIconSmall));

        InitializeLanguageSystem();
        av_log_set_level(AV_LOG_INFO);
        av_log_set_callback(FfmpegLogCallback);

        // Init SDL
        if (SDL_Init(SDL_INIT_VIDEO) < 0) {
            std::wstring sdlError = utf8_to_wstring(SDL_GetError());
            std::wstring errorMsg = L"SDL could not initialize! Error: " + sdlError;
            MessageBox(hDlg, errorMsg.c_str(), L"SDL Error", MB_OK);
            EndDialog(hDlg, -1);
            return (INT_PTR)FALSE;
        }
        int imgFlags = IMG_INIT_JPG;
        if (!(IMG_Init(imgFlags) & imgFlags)) {
            std::wstring imgError = utf8_to_wstring(IMG_GetError());
            std::wstring errorMsg = L"SDL_image could not initialize for JPG support! Error: " + imgError;
            MessageBox(hDlg, errorMsg.c_str(), L"SDL_image Error", MB_OK);
            SDL_Quit();
            EndDialog(hDlg, -1);
            return (INT_PTR)FALSE;
        }

        g_fluentDpi = GetDpiForWindow(hDlg);
        if (!g_fluentDpi) g_fluentDpi = 96;
        SHSTOCKICONINFO folderIcon{};
        folderIcon.cbSize = sizeof(folderIcon);
        if (SUCCEEDED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_ICON | SHGSI_LARGEICON, &folderIcon))) {
            g_hFluentFolderIcon = folderIcon.hIcon;
        }
        const int iconSize = FluentPx(kFluentBrowseIconSize);
        g_hFluentPlaylistIcon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(IDI_PLAYLIST), IMAGE_ICON, iconSize, iconSize, LR_DEFAULTCOLOR));
        RECT frame = {};
        AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(hDlg, GWL_STYLE)), FALSE,
            static_cast<DWORD>(GetWindowLongPtrW(hDlg, GWL_EXSTYLE)), g_fluentDpi);
        MONITORINFO monitor = { sizeof(monitor) };
        const bool hasWorkArea = GetMonitorInfoW(MonitorFromWindow(hDlg, MONITOR_DEFAULTTOPRIMARY), &monitor) != FALSE;
        const RECT& work = monitor.rcWork;
        const int workWidth = work.right - work.left;
        const int workHeight = work.bottom - work.top;
        const int frameWidth = frame.right - frame.left;
        const int preferredWidth = FluentPx(960) + frameWidth;
        const int width = hasWorkArea ? (std::min)(preferredWidth, workWidth) : preferredWidth;
        const int preferredHeight = frame.bottom - frame.top + FluentPx(kFluentTopPadding) +
            FluentMainCoverWidth(width - frameWidth) + FluentPx(kFluentSpectrumHeight) +
            2 * FluentPx(kFluentSidePadding) +
            FluentLargePx(kFluentStatusHeight);
        const int height = hasWorkArea ? (std::min)(preferredHeight, workHeight) : preferredHeight;
        SetWindowPos(hDlg, nullptr,
            work.left + (workWidth - width) / 2,
            work.top + (workHeight - height) / 2,
            width, height, SWP_NOZORDER | SWP_NOACTIVATE | (hasWorkArea ? 0 : SWP_NOMOVE));

      
        //для окна сдл
        g_hStatic = GetDlgItem(hDlg, IDC_STATIC_SDL);
        g_hbrBlack = CreateSolidBrush(RGB(0, 0, 0));
        Gdiplus::GdiplusStartupInput gdiStartup;
        Gdiplus::GdiplusStartup(&g_fluentGdiToken, &gdiStartup, nullptr);
        SetWindowSubclass(g_hStatic, FluentSpectrumSubclassProc, 0, 0);
        const int listFontSize = MulDiv(FluentLargePx(14), 4, 5);
        hListboxFont = CreateFluentFont(listFontSize);
        g_hFluentListHeadingFont = CreateFluentFont(listFontSize, FW_SEMIBOLD);
        g_hFluentHistoryTimeFont = CreateFluentFont(MulDiv(FluentLargePx(12), 4, 5));
        g_hFluentStationNameFont = CreateFluentFont(FluentPx(12));
        g_hFluentVolumeFont = CreateFluentFont(FluentPx(12), FW_SEMIBOLD);
        g_hFluentSmallFont = CreateFluentFont(FluentLargePx(12));
        g_hCompactTextFont = CreateFluentFont(FluentPx(14));
        if (const HWND tabs = GetDlgItem(hDlg, IDC_MAIN_LIST_TABS)) {
            SendMessageW(tabs, WM_SETFONT, reinterpret_cast<WPARAM>(hListboxFont), FALSE);
            SetWindowSubclass(tabs, FluentListTabsProc, 0, 0);
        }
        HWND history = GetDlgItem(hDlg, IDC_LIST2);
        SendMessageW(history, WM_SETFONT, reinterpret_cast<WPARAM>(hListboxFont), FALSE);
        SendMessageW(history, LB_SETITEMHEIGHT, 0, FluentLargePx(kFluentRowHeight));
        SetWindowSubclass(history, FluentBufferedListProc, 0, FALSE);

        g_hVolumeButton = GetDlgItem(hDlg, IDC_BUTTON_VOLUME);
        SendMessageW(g_hVolumeButton, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
        SendMessageW(g_hVolumeButton, TBM_SETLINESIZE, 0, kFluentVolumeStep);
        SendMessageW(g_hVolumeButton, TBM_SETPAGESIZE, 0, 10);
        SetWindowSubclass(g_hVolumeButton, FluentVolumeSubclassProc, 0, 0);
        for (const int id : { IDC_BUTTON_REV, IDC_BUTTON_PP, IDC_BUTTON_FORV, IDC_BUTTON_PREVIOUS_STATION,
            IDC_BUTTON_REC, IDC_BUTTON_EQ, IDC_ST_SETTING }) {
            SetWindowSubclass(GetDlgItem(hDlg, id), FluentTransportSubclassProc, 0, 0);
        }
        g_hNowPlayingBar = GetDlgItem(hDlg, IDC_STATIC_NOW_PLAYING_BAR);
        SetupMainDialogTooltips(hDlg);
        CompactModeCallbacks compactCallbacks;
        compactCallbacks.getTitleText = GetCompactModeTitleText;
        compactCallbacks.getElapsedText = GetCompactModeElapsedText;
        compactCallbacks.isPlaybackRunning = IsCompactModePlaybackRunning;
        compactCallbacks.refreshTooltips = RefreshCompactModeTooltips;
        compactCallbacks.invalidateNormalText = InvalidateCompactModeNormalText;
        compactCallbacks.showContextMenu = ShowCompactContextMenu;
        compactCallbacks.rememberPosition = RememberCompactModePosition;
        CompactModeConfigure(hDlg, g_hStatic, g_hCompactTextFont, FluentPx(16), compactCallbacks);
        StationPlaylistCatalog savedCatalog;
        std::optional<MainBrowseState> savedView;
        std::vector<PlaylistItem> legacyStations;
        int selectedIndex = -1;
        loadPlaylistFromDat(L"app.dat", legacyStations, selectedIndex, savedCatalog, savedView);
        g_restoreLocalFolder = savedView ? std::move(savedView->localFolder) : g_lastLocalFolder;
        if (savedView) g_restoreLocalTrack = std::move(savedView->localTrack);
        StartLocalLoudnessCache();
        SetLocalLoudnessEnabled(g_enableLocalPreGain);
        auto& legacy = g_stationPlaylists[kDefaultStationPlaylist];
        if (selectedIndex >= 0 && selectedIndex < static_cast<int>(legacyStations.size())) {
            legacy.selectedUrl = legacyStations[selectedIndex].url;
            if (!savedCatalog.configured) {
                g_activeRadio = { kDefaultStationPlaylist, legacy.selectedUrl };
                g_activeRadioFallback = legacyStations[selectedIndex];
            }
        }
        legacy.stations = std::move(legacyStations);
        if (!savedCatalog.configured) g_stationPlaylistPaths.emplace_back(kDefaultStationPlaylist);
        for (auto& saved : savedCatalog.entries) {
            auto path = NormalizeStationPlaylistPath(saved.path);
            if (path.empty() || IsRegisteredPlaylist(path)) continue;
            auto& entry = g_stationPlaylists[path];
            if (path == kDefaultStationPlaylist && !entry.stations.empty()) {
                PreserveStationStateByUrl(saved.stations, entry.stations);
                for (auto& station : saved.stations) {
                    if (FindStationRow(entry.stations, station.url) < 0) entry.stations.push_back(std::move(station));
                }
            }
            else entry.stations = std::move(saved.stations);
            entry.selectedUrl = std::move(saved.selectedUrl);
            g_stationPlaylistPaths.push_back(std::move(path));
        }
        const auto activePath = NormalizeStationPlaylistPath(savedCatalog.lastRadioPlaylist);
        if (IsRegisteredPlaylist(activePath) && !savedCatalog.lastRadioUrl.empty()) {
            g_activeRadio = { activePath, savedCatalog.lastRadioUrl };
            const auto& stations = g_stationPlaylists.at(activePath).stations;
            const int row = FindStationRow(stations, g_activeRadio.url);
            if (row >= 0) g_activeRadioFallback = stations[row];
            g_activeRadioFallback.url = g_activeRadio.url;
        }
        CompactModeSetAlwaysOnTop(hDlg, g_compactModeAlwaysOnTop);
        CompactModeSetWithoutSpectrum(hDlg, g_compactModeWithoutSpectrum);
        CompactModeSetSavedPosition(
            g_compactModePositionSaved,
            g_compactModeX,
            g_compactModeY);
        if (!LoadLanguageById(g_languageId)) {
            g_languageId = L"russian";
            LoadLanguageById(g_languageId);
        }
        ApplyMainDialogLanguage(hDlg);

        HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
        SendMessageW(hListView, WM_SETFONT, reinterpret_cast<WPARAM>(hListboxFont), FALSE);
        g_hMediaRowHeightImageList = ImageList_Create(1, FluentPx(kFluentMediaRowHeight) - 1, ILC_COLOR32, 1, 1);
        g_hCatalogRowHeightImageList = ImageList_Create(1, FluentPx(kFluentCatalogRowHeight) - 1, ILC_COLOR32, 1, 1);
        const auto catalogRowHeightImages = g_hCatalogRowHeightImageList ?
            g_hCatalogRowHeightImageList : g_hMediaRowHeightImageList;
        if (g_hMediaRowHeightImageList) {
            ListView_SetImageList(hListView, g_hMediaRowHeightImageList, LVSIL_SMALL);
        }
        ListView_SetExtendedListViewStyle(hListView, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        StartCoverArtworkWorkers();
        SetWindowSubclass(hListView, FluentBufferedListProc, 0, TRUE);
        LVCOLUMNW column = {};
        column.mask = LVCF_WIDTH;
        column.cx = FluentPx(400);
        ListView_InsertColumn(hListView, 0, &column);
        const HWND folders = GetDlgItem(hDlg, IDC_FOLDER_LIST);
        SendMessageW(folders, WM_SETFONT, reinterpret_cast<WPARAM>(hListboxFont), FALSE);
        ListView_SetImageList(folders, catalogRowHeightImages, LVSIL_SMALL);
        ListView_SetExtendedListViewStyle(folders, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_INFOTIP);
        ListView_InsertColumn(folders, 0, &column);
        ListView_SetItemCount(folders, static_cast<int>(g_localFolders.size()));
        SetWindowSubclass(folders, FluentBufferedListProc, 0, 2);
        SetWindowSubclass(GetDlgItem(hDlg, IDC_LOCAL_SEEK), LocalSeekProc, 0, 0);
        const HWND catalog = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
        SendMessageW(catalog, WM_SETFONT, reinterpret_cast<WPARAM>(hListboxFont), FALSE);
        ListView_SetImageList(catalog, catalogRowHeightImages, LVSIL_SMALL);
        ListView_SetExtendedListViewStyle(catalog, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_INFOTIP);
        ListView_InsertColumn(catalog, 0, &column);
        ListView_SetItemCount(catalog, static_cast<int>(g_stationPlaylistPaths.size()));
        SetWindowSubclass(catalog, FluentBufferedListProc, 0, 3);
        for (const int id : { IDC_FOLDER_ADD, IDC_FOLDER_BACK, IDC_FOLDER_REFRESH,
            IDC_PLAYLIST_ADD, IDC_PLAYLIST_BACK, IDC_PLAYLIST_REFRESH }) {
            SetWindowSubclass(GetDlgItem(hDlg, id), FluentTransportSubclassProc, 0, 0);
        }
        FillListViewFromPlaylist(hListView);
        const auto initialTab = savedView ? savedView->tab : MainListTab::Stations;
        TabCtrl_SetCurSel(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS), static_cast<int>(initialTab));
        LayoutFluentMainWindow(hDlg);
        ShowMainTabContent(hDlg);
        ApplyFluentPalette(hDlg);
        InvalidateVolumeButton();

        if (initialTab == MainListTab::Folders ||
            ((g_activeRadio.url.empty() || !ShowCachedStationArtwork(hDlg, g_activeRadio.url)) &&
                !ShowMainArtwork(hDlg, kCurrentTrackCoverFile))) {
            InvalidateRect(GetDlgItem(hDlg, IDC_STATIC_IMG), nullptr, FALSE);
        }

        const auto lastPath = NormalizeStationPlaylistPath(savedCatalog.lastOpened);
        if (IsRegisteredPlaylist(lastPath)) g_lastStationPlaylist = lastPath;
        const auto openPath = savedView ? NormalizeStationPlaylistPath(savedView->stationPlaylist) : lastPath;
        if (IsRegisteredPlaylist(openPath)) {
            OpenStationPlaylist(hDlg, openPath);
            g_restoreStationPlaylistPath = openPath;
        }

        return (INT_PTR)TRUE;
    }
    case WM_ACTIVATE:
    {
        WORD activationState = LOWORD(wParam);
        if (activationState == WA_INACTIVE) {
            HWND hFocus = GetFocus();
            if (hFocus && IsChild(hDlg, hFocus)) {
                const int controlId = GetDlgCtrlID(hFocus);
                switch (controlId) {
                case IDC_BUTTON_PP:
                case IDC_BUTTON_REV:
                case IDC_BUTTON_FORV:
                case IDC_BUTTON_PREVIOUS_STATION:
                case IDC_BUTTON_REC:
                case IDC_BUTTON_VOLUME:
                case IDC_BUTTON_EQ:
                case IDC_ST_SETTING:
                    SetFocus(hDlg);
                    break;
                default:
                    break;
                }
            }
        }
        else if (HIWORD(wParam) == 0 && ShouldEnsureForeground(hDlg)) {
            ForceForegroundWindow(hDlg);
            PostMessageW(hDlg, WM_APP_ENSURE_FOREGROUND, 0, 0);
        }
        break;
    }

    case WM_MOUSEACTIVATE:
        if (LOWORD(lParam) == HTMINBUTTON) {
            g_minimizeToTrayFromCaptionButton = true;
            return MA_ACTIVATE;
        }
        break;

    case WM_NCLBUTTONDOWN:
        if (wParam == HTMINBUTTON) {
            g_minimizeToTrayFromCaptionButton = true;
        }
        break;

    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_RESTORE) {
            RestoreMainWindowFromTaskbar(hDlg);
            return (INT_PTR)TRUE;
        }
        if ((wParam & 0xFFF0) == SC_MINIMIZE) {
            const bool sendToTray = g_minimizeToTrayFromCaptionButton &&
                g_minimizeToTray &&
                !g_isReallyExiting &&
                !g_restoringFromTray;
            g_minimizeToTrayFromCaptionButton = false;

            if (sendToTray) {
                HideMainWindowToTray(hDlg);
                return (INT_PTR)TRUE;
            }
        }
        break;

    case WM_GETMINMAXINFO:
        if (CompactModeHandleGetMinMaxInfo(hDlg, lParam)) {
            return (INT_PTR)TRUE;
        }
        break;

    case WM_NCHITTEST:
    {
        INT_PTR hitResult = 0;
        if (CompactModeHandleNcHitTest(hDlg, lParam, hitResult)) {
            return hitResult;
        }
        break;
    }

    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) {
            RequestStationThumbnails(nullptr);
            if (!CompactModeIsActive() && IsWindow(hDlg)) {
                SetWindowPos(hDlg, HWND_NOTOPMOST, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            }
        }
        else if (CompactModeIsActive()) {
            CompactModeLayout(hDlg);
            InvalidateRect(hDlg, nullptr, TRUE);
            return (INT_PTR)TRUE;
        }
        g_minimizeToTrayFromCaptionButton = false;
        break;
    case WM_LBUTTONDOWN:
    {
        if (CompactModeIsActive()) {
            CompactModeBeginDrag(hDlg);
            return (INT_PTR)TRUE;
        }

        // Начинаем перетаскивание окна
        ReleaseCapture(); // важно для корректного drag
        SendMessage(hDlg, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        break;
    }
    case WM_MOUSEMOVE:
        if (CompactModeHandleMouseMove(hDlg)) {
            return (INT_PTR)TRUE;
        }
        break;

    case WM_LBUTTONUP:
        if (CompactModeIsActive()) {
            CompactModeEndDrag(hDlg);
            return (INT_PTR)TRUE;
        }
        break;

    case WM_CAPTURECHANGED:
        CompactModeEndDrag(hDlg);
        break;

    case WM_HSCROLL:
        if (g_hVolumeButton && reinterpret_cast<HWND>(lParam) == g_hVolumeButton) {
            ApplyFluentVolume();
            return TRUE;
        }
        break;
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
    case WM_SETTINGCHANGE:
        if (g_hFluentPaper) {
            const COLORREF oldPaper = g_fluent.paper;
            const COLORREF oldAccent = g_fluent.accent;
            ApplyFluentPalette(hDlg);
            if (oldPaper != g_fluent.paper || oldAccent != g_fluent.accent) {
                g_coverLabelsTexture.reset();
                if (!CompactModeIsActive() && IsWindowVisible(hDlg) && !IsIconic(hDlg)) {
                    redrawCoverImage(hDlg);
                }
            }
        }
        break;
    case WM_ERASEBKGND:
        if (!CompactModeIsActive() && g_hFluentPaper) return TRUE;
        break;
    case WM_CTLCOLORBTN:
    {
        DWORD_PTR data = 0;
        if (GetWindowSubclass(reinterpret_cast<HWND>(lParam), FluentTransportSubclassProc, 0, &data)) {
            return reinterpret_cast<INT_PTR>(GetStockObject(NULL_BRUSH));
        }
        break;
    }
    case WM_CTLCOLORLISTBOX:
        if (GetDlgCtrlID(reinterpret_cast<HWND>(lParam)) == IDC_LIST2 && g_hFluentPaper) {
            SetBkColor(reinterpret_cast<HDC>(wParam), g_fluent.paper);
            SetTextColor(reinterpret_cast<HDC>(wParam), g_fluent.ink);
            return reinterpret_cast<INT_PTR>(g_hFluentPaper);
        }
        break;
    case WM_CTLCOLORSTATIC:
    {
        HDC hdc = (HDC)wParam;
        HWND hwndCtl = (HWND)lParam;

        SetBkMode(hdc, TRANSPARENT);

        if (hwndCtl == g_hStatic) {
            return (INT_PTR)g_hbrBlack; // кисть для фона для sdl2 окна спектра
        }
        if (hwndCtl == GetDlgItem(hDlg, IDC_FOLDER_LABEL) || hwndCtl == GetDlgItem(hDlg, IDC_PLAYLIST_LABEL)) {
            return reinterpret_cast<INT_PTR>(GetStockObject(NULL_BRUSH));
        }

        break;

    }
    case WM_TIMER:
    {
        if (wParam == IDT_COMPACT_TITLE_SCROLL) {
            CompactModeAdvanceTitleScroll(hDlg);
            return TRUE;
        }
        if (wParam == kMissingLocalTrackTimer) {
            KillTimer(hDlg, kMissingLocalTrackTimer);
            g_missingLocalTrackName.clear();
            InvalidateNowPlayingBar(hDlg, false);
            return TRUE;
        }

        if (wParam == 1)
        {
            KillTimer(hDlg, 1); // одноразовый

        }

        if (wParam == IDT_COVER_RESTORE) {

            if (!CompactModeIsActive() && !redrawCoverImage(hDlg)) {

				//LogToUI("Failed to redraw IDT_COVER_RESTORE cover image after UAC");

            }

            return TRUE;
        }

        if (wParam == 2) {

            KillTimer(hDlg, 2); // одноразовый
        }

        if (wParam == ID_TIMER_METADATA)
        {
            // таймер метаданных
            if (!g_localMode && !g_quit_flag.load()) update_stream_metadata();
        }
        break;
    }
    case WM_APP_ENSURE_FOREGROUND:
        if (ShouldEnsureForeground(hDlg)) {
            ForceForegroundWindow(hDlg);
            if (CompactModeIsActive()) {
                CompactModeApplyZOrder(hDlg);
            }
            else {
                SetWindowPos(hDlg, HWND_NOTOPMOST, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            }
        }
        return (INT_PTR)TRUE;

    case WM_APP_COMPACT_SPECTRUM_DRAG:
        if (wParam == kCompactSpectrumDragBegin) {
            CompactModeBeginDrag(hDlg);
        }
        else if (wParam == kCompactSpectrumDragMove) {
            CompactModeHandleMouseMove(hDlg);
        }
        else if (wParam == kCompactSpectrumDragEnd) {
            CompactModeEndDrag(hDlg);
        }
        return (INT_PTR)TRUE;

    case WM_APP_SET_VOLUME_SLIDER:
    {
        const float volume = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(wParam) / 100.0f));
        current_volume.store(volume);
        UpdateFilterSettings();
        InvalidateVolumeButton();
        return 0;
    }
    case WM_APP_STATION_PLAYLIST_LOADED:
    {
        std::vector<PlaylistLoadResult> results;
        {
            std::lock_guard lock(g_stationPlaylistLoadMutex);
            results.swap(g_stationPlaylistLoadResults);
        }
        for (auto& result : results) {
            auto* entry = FindRadioPlaylist(result.path);
            if (!entry || entry->revision != result.revision) continue;
            entry->loading = false;
            entry->unavailable = !result.readable;
            const bool viewed = SameLocalPath(g_openStationPlaylist, result.path);
            const bool restoring = viewed && SameLocalPath(g_restoreStationPlaylistPath, result.path);
            if (restoring) g_restoreStationPlaylistPath.clear();
            if (result.readable) {
                PreserveStationStateByUrl(entry->stations, result.stations);
                if (SameLocalPath(g_activeRadio.playlistPath, result.path)) {
                    if (const auto* station = ActiveStation()) g_activeRadioFallback = *station;
                    if (!entry->loaded && FindStationRow(result.stations, g_activeRadio.url) < 0) {
                        g_activeRadio = {};
                        g_activeRadioFallback = {};
                    }
                }
                entry->stations = std::move(result.stations);
                entry->version = result.version;
                entry->text = std::move(result.text);
                entry->loaded = true;
                if (entry->text.editable) QueuePlaylistNameResolution(result.path, *entry);
            }
            if (viewed) {
                if (result.readable) g_lastStationPlaylist = result.path;
                if (restoring && !result.readable) {
                    OpenStationPlaylist(hDlg, {});
                }
                else {
                    ShowSelectedMainList(hDlg);
                    if (result.readable) RebuildViewedStationList(hDlg, restoring);
                    else InvalidateRect(GetDlgItem(hDlg, IDC_LIST_URL), nullptr, FALSE);
                }
            }
            InvalidateRect(GetDlgItem(hDlg, IDC_PLAYLIST_LIST), nullptr, FALSE);
            if (SameLocalPath(g_activeRadio.playlistPath, result.path)) InvalidateNowPlayingBar(hDlg);
        }
        return TRUE;
    }
    case WM_APP_PLAYLIST_NAME_RESOLVED:
    {
        std::unique_ptr<PlaylistNameResolvedPayload> payload(reinterpret_cast<PlaylistNameResolvedPayload*>(lParam));
        if (!payload || !IsRegisteredPlaylist(payload->path)) return 0;
        auto* entry = FindRadioPlaylist(payload->path);
        if (!entry || !entry->loaded || entry->revision != payload->revision || entry->loading) return 0;
        const int row = FindStationRow(entry->stations, payload->url);
        if (row < 0) return 0;
        auto& station = entry->stations[row];
        if (!station.name.empty() && station.name != station.url) return 0;

        auto oldName = std::exchange(station.name, std::move(payload->name));
        if (!SavePlaylistToM3U(payload->path, entry->stations)) {
            station.name = std::move(oldName);
            return 0;
        }
        SaveAppSettings();
        if (SameLocalPath(payload->path, g_openStationPlaylist)) {
            const HWND list = GetDlgItem(hDlg, IDC_LIST_URL);
            ListView_SetItemText(list, row, 0, const_cast<LPWSTR>(station.name.c_str()));
            InvalidateStationRow(list, row);
        }
        InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_APP_LOCAL_LIBRARY:
    {
        const HWND list = GetDlgItem(hDlg, IDC_FOLDER_LIST);
        for (auto& update : TakeLocalLibraryUpdates()) {
            if (update.revision != g_localFolderRevision || g_openLocalFolder.empty()) continue;
            if (update.kind == LocalLibraryUpdate::Kind::Scan) {
                g_localFolderLoading = false;
                const bool refreshing = std::exchange(g_localFolderRefreshing, false);
                const bool restoring = g_localFolderRestore == LocalFolderRestore::Loading;
                g_localFolderRestore = LocalFolderRestore::Done;
                if (!update.accessible && restoring) {
                    SetLocalFolderView(hDlg, {});
                    continue;
                }
                if (update.accessible) {
                    if (update.path.size() <= kLocalMaxPathChars) g_lastLocalFolder = update.path;
                    g_localQueue->RefreshFromScan(update.path, update.files);
                    const auto& lastQueue = g_lastPlayedLocal.queue;
                    const auto& previousQueue = g_previousPlayedLocal.queue;
                    if (lastQueue && lastQueue != g_localQueue) {
                        lastQueue->RefreshFromScan(update.path, update.files);
                    }
                    if (previousQueue && previousQueue != g_localQueue && previousQueue != lastQueue) {
                        previousQueue->RefreshFromScan(update.path, update.files);
                    }
                    if (update.completeScan) RequestLocalLoudnessScan(update.path, update.files);
                }
                auto& unavailable = g_unavailableLocalFolders;
                unavailable.erase(std::remove_if(unavailable.begin(), unavailable.end(),
                    [&](const auto& path) { return SameLocalPath(path, update.path); }), unavailable.end());
                if (!update.accessible) unavailable.push_back(update.path);
                ApplyLocalFolderScan(list, update, refreshing);
                UpdateLocalLoudnessPriority(hDlg);
            }
            else if (const auto row = g_localRowByPath.find(update.path); row != g_localRowByPath.end()) {
                if (update.kind == LocalLibraryUpdate::Kind::RestoredTrack) {
                    const auto artwork = std::move(update.info.artwork);
                    if (update.accessible && g_playbackGeneration.load() == 0 &&
                        TabCtrl_GetCurSel(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS)) == static_cast<int>(MainListTab::Folders) &&
                        ListView_GetNextItem(list, -1, LVNI_SELECTED) == static_cast<int>(row->second)) {
                        ShowRestoredLocalCover(hDlg, update.info, artwork);
                    }
                }
                if (g_localRows[row->second].probed) continue;
                StoreLocalTrackRowInfo(list, row->second, std::move(update.info));
            }
        }
        SyncLocalSeek(hDlg);
        return TRUE;
    }
    case WM_APP_LOCAL_WAVEFORM:
        if (wParam) {
            g_localSeek.syncPending = false;
            SyncLocalSeek(hDlg);
            UpdateLocalLoudnessPriority(hDlg);
        }
        else if (TakeLocalWaveform(g_localSeek.waveform)) {
            SyncLocalSeek(hDlg);
        }
        return TRUE;
    case WM_APP_LOCAL_PLAYBACK:
    {
        using Kind = LocalPlaybackUpdate::Kind;
        for (auto& update : TakeLocalPlaybackUpdates()) {
            if (!g_localMode || !g_localInProgress || update.generation != g_localGeneration ||
                update.generation != g_playbackGeneration.load()) continue;
            if (update.kind == Kind::Ready) {
                g_localNowPlaying = std::move(update.info);
                g_localTrackInfoReady = true;
                g_nowPlayingStatus.clear();
                SyncLocalSeek(hDlg);
                // Draw the new caption and cover together, with no placeholder between images.
                InvalidateNowPlayingBar(hDlg, false);
                const bool hasArtwork = !g_localNowPlaying.artwork.empty();
                const bool loaded = (hasArtwork || !CompactModeIsActive()) && ShowMainArtwork(hDlg, nullptr,
                    hasArtwork ? CoverArtworkKind::TrackCover : CoverArtworkKind::LocalPlaceholder,
                    false, hasArtwork ? &g_localNowPlaying.artwork : nullptr);
                g_localNowPlaying.artwork = {};
                if (!hasArtwork && !loaded) ClearCoverArtwork();
                if (!loaded && !CompactModeIsActive()) {
                    if (getCoverRendererWindow()) {
                        if (IsWindowVisible(hDlg) && !IsIconic(hDlg)) redrawCoverImage(hDlg);
                    }
                    else {
                        const HWND cover = GetDlgItem(hDlg, IDC_STATIC_IMG);
                        ShowWindow(cover, SW_SHOWNA);
                        InvalidateRect(cover, nullptr, FALSE);
                    }
                }
            }
            else if (update.kind == Kind::PreGain) {
                if (g_localPreGainDb != update.preGainDb) {
                    g_localPreGainDb = update.preGainDb;
                    InvalidateNowPlayingBar(hDlg, false);
                }
            }
            else if (update.kind == Kind::OutputReconnecting) {
                g_localPositionMs = update.positionMs;
                g_localElapsedSeconds = static_cast<int>(update.positionMs / 1000);
                g_nowPlayingStatus = TrString("status.audio_device_changed", L"Аудиоустройство изменено, переинициализация...");
                g_limiterRiderStatus.clear();
                g_lufsNormalizerStatus.clear();
                InvalidateNowPlayingBar(hDlg, false);
                InvalidateRect(GetDlgItem(hDlg, IDC_LOCAL_SEEK), nullptr, FALSE);
            }
            else if (update.kind == Kind::OutputRecovered) {
                g_nowPlayingStatus.clear();
                InvalidateNowPlayingBar(hDlg, false);
            }
            else if (update.kind == Kind::Position) {
                if (const auto* path = g_localQueue->Current()) {
                    if (!SameLocalPath(*path, g_lastPlayedLocal.path)) {
                        g_previousPlayedLocal = std::move(g_lastPlayedLocal);
                        g_lastPlayedLocal.path = *path;
                    }
                    g_lastPlayedLocal.queue = g_localQueue;
                }
                g_localPositionMs = update.positionMs;
                const int seconds = static_cast<int>(update.positionMs / 1000);
                if (g_localElapsedSeconds != seconds) {
                    g_localElapsedSeconds = seconds;
                    InvalidateNowPlayingBar(hDlg, false);
                }
                const HWND seek = GetDlgItem(hDlg, IDC_LOCAL_SEEK);
                if (IsWindowVisible(seek)) InvalidateRect(seek, nullptr, FALSE);
            }
            else {
                if (update.kind == Kind::FileMissing) {
                    if (const auto* path = g_localQueue->Current()) ReportMissingLocalTrack(hDlg, *path);
                }
                if (g_localAutoAdvance &&
                    (update.kind == Kind::End || (g_localAdvanceOnError &&
                        (update.kind == Kind::FileMissing || update.kind == Kind::FileError))) &&
                    StepLocalTrack(hDlg, 1, true)) continue;
                g_localInProgress = g_localAutoAdvance = false;
                QueuePlaybackRequest({});
                g_nowPlayingStatus = update.kind == Kind::OutputError ?
                    TrString("status.audio_output_init_error", L"Ошибка аудиовывода") :
                    (update.kind == Kind::FileError || update.kind == Kind::SeekError) ?
                    TrString("folders.file_error", L"Не удалось воспроизвести файл") :
                    TrString("status.stopped", L"Остановлено");
                UpdatePlayPauseButtonIcon(hDlg);
                InvalidateLocalTrackRow(hDlg, g_localQueue->Current());
                SyncLocalSeek(hDlg);
                InvalidateNowPlayingBar(hDlg);
            }
        }
        return TRUE;
    }
    case WM_APP_STATION_NAME_FROM_ICY:
    {
        std::unique_ptr<StationNameFromIcyPayload> payload(reinterpret_cast<StationNameFromIcyPayload*>(lParam));
        if (!payload || g_localMode) {
            return 0;
        }
        if (!g_enableIcyStationNameUpdates) {
            return 0;
        }
        if (payload->generation != g_playbackGeneration.load()) {
            return 0;
        }
        auto* station = ActiveStation();
        if (!station || g_localMode) return 0;
        if (station->disable_name_icy) {
            station->name_icy.clear();
            return 0;
        }
        std::wstring stationName = TrimWide(payload->name);
        if (stationName.empty()) {
            return 0;
        }
        if (stationName.size() > 128) {
            stationName.resize(128);
            stationName = TrimWide(stationName);
        }
        if (stationName.empty()) {
            return 0;
        }

        if (station->name_icy == stationName) {
            return 0;
        }

        station->name_icy = stationName;

        HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
        if (!hListView) {
            return 0;
        }

        InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_APP_STATION_ARTWORK_DUE:
    {
        std::unique_ptr<std::wstring> sourceUrl(reinterpret_cast<std::wstring*>(lParam));
        const auto generation = static_cast<unsigned long>(wParam);
        const auto* station = ActiveStation();
        if (!sourceUrl || g_localMode || generation != g_playbackGeneration.load() || !running.load() ||
            g_trackMetadataGeneration == generation || g_stationArtworkGeneration == generation ||
            !station || g_activeRadio.url != *sourceUrl) {
            return 0;
        }

        const std::wstring name = TrimWide(GetPlaylistDisplayName(*station));
        if (!name.empty() && name != *sourceUrl && name.find(L"://") == std::wstring::npos) {
            g_stationArtworkGeneration = generation;
            InvalidateStationRow(GetDlgItem(hDlg, IDC_LIST_URL), ViewedPlayingRow());
            if (g_displayedStationArtworkUrl != *sourceUrl && !ShowCachedStationArtwork(hDlg, *sourceUrl)) {
                QueueStationArtworkSearch(name, *sourceUrl, generation);
            }
        }
        return 0;
    }
    case WM_APP_METADATA_UPDATED:
    {
        std::unique_ptr<TrackMetadataPayload> metadata(reinterpret_cast<TrackMetadataPayload*>(lParam));
        if (!metadata || g_localMode || wParam != g_playbackGeneration.load()) {
            return 0;
        }

        if (!metadata->stationUrl.empty() && g_activeRadio.url != metadata->stationUrl) return 0;
        if (auto* station = ActiveStation(); station && !metadata->stationUrl.empty() && !metadata->track.title.empty() &&
            (station->lastTrack.title != metadata->track.title || station->lastTrack.artist != metadata->track.artist)) {
            station->lastTrack = metadata->track;
            InvalidateStationRow(GetDlgItem(hDlg, IDC_LIST_URL), ViewedPlayingRow());
        }

        const bool titleChanged = g_nowPlayingTitle != metadata->text;
        g_nowPlayingTitle = metadata->text;
        const auto generation = static_cast<unsigned long>(wParam);
        if (g_trackMetadataGeneration != generation &&
            (!TrimWide(metadata->track.artist).empty() || !TrimWide(metadata->track.title).empty())) {
            g_trackMetadataGeneration = generation;
            if (g_stationArtworkGeneration == generation) {
                InvalidateStationRow(GetDlgItem(hDlg, IDC_LIST_URL), ViewedPlayingRow());
            }
        }
        if (g_stationArtworkGeneration != generation || g_trackMetadataGeneration == generation) {
            QueueCoverLookup(g_nowPlayingTitle, metadata->stationUrl, generation);
        }
        if (running.load() && g_rec_semafor.load() && g_trackMetadataGeneration == generation) {
            if (!g_activeRadio.url.empty()) {
                UpdateRecordingTrack(wstring_to_utf8(TrimWide(g_nowPlayingTitle)),
                    wstring_to_utf8(g_activeRadio.url), generation);
            }
        }
        if (HWND history = GetDlgItem(hDlg, IDC_LIST2); history && metadata->appendHistory && !metadata->text.empty()) {
            // WM_SETREDRAW(TRUE) can reveal a hidden control; leave inactive tabs alone.
            const bool visible = IsWindowVisible(history) != FALSE;
            if (visible) SendMessageW(history, WM_SETREDRAW, FALSE, 0);
            const LRESULT previousSelection = SendMessageW(history, LB_GETCURSEL, 0, 0);
            const auto row = SendMessageW(history, LB_INSERTSTRING, 0, reinterpret_cast<LPARAM>(metadata->text.c_str()));
            if (row == 0) {
                FluentHistoryEntry entry = { std::move(metadata->text), {} };
                SYSTEMTIME now = {};
                GetLocalTime(&now);
                swprintf_s(entry.time, L"%02u:%02u", static_cast<unsigned>(now.wHour), static_cast<unsigned>(now.wMinute));
                g_fluentHistory.insert(g_fluentHistory.begin(), std::move(entry));
                if (g_fluentHistory.size() > 100) {
                    SendMessageW(history, LB_DELETESTRING, 100, 0);
                    g_fluentHistory.pop_back();
                }
                const LRESULT selection = previousSelection >= 0 &&
                    previousSelection + 1 < static_cast<LRESULT>(g_fluentHistory.size())
                    ? previousSelection + 1 : LB_ERR;
                if (SendMessageW(history, LB_GETCURSEL, 0, 0) != selection) {
                    SendMessageW(history, LB_SETCURSEL, static_cast<WPARAM>(selection), 0);
                }
                SendMessageW(history, LB_SETTOPINDEX, 0, 0);
            }
            if (visible) {
                SendMessageW(history, WM_SETREDRAW, TRUE, 0);
                RedrawWindow(history, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_NOERASE);
            }
        }
        if (titleChanged) InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_APP_FFMPEG_STATUS:
    {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        if (!text || g_localMode) {
            return 0;
        }

        g_nowPlayingStatus = *text;
        InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_APP_STREAM_INFO:
    {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        if (!text || g_localMode) {
            return 0;
        }

        if (text->empty()) {
            g_nowPlayingStreamInfo.clear();
            InvalidateNowPlayingBar(hDlg);
            return 0;
        }

        if (!g_audioStreamInfoAllowed.load()) {
            return 0;
        }

        g_nowPlayingStreamInfo = *text;
        InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_APP_LIMITER_RIDER_STATUS:
    {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        if (!text) {
            return 0;
        }

        g_limiterRiderStatus = *text;
        InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_APP_LUFS_NORMALIZER_STATUS:
    {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        if (!text || !g_enableLufsGainNormalizer || wParam != g_playbackGeneration.load()) {
            return 0;
        }

        g_lufsNormalizerStatus = *text;
        InvalidateNowPlayingBar(hDlg);
        return 0;
    }
    case WM_COMMAND:
    {
        if (LOWORD(wParam) == IDC_STATIC_IMG && HIWORD(wParam) == STN_DBLCLK) {
            CompactModeEnter(hDlg);
            return TRUE;
        }
        switch (LOWORD(wParam))
        {
        case IDOK:
        case IDCANCEL:
            // DialogBox synthesizes IDOK/IDCANCEL for Enter/Escape even though
            // the main window has no OK or Cancel command. Ignore both so
            // keyboard navigation cannot terminate the application.
            return (INT_PTR)TRUE;

        case IDM_TRAY_RESTORE:
            RestoreNormalWindowForMenuCommand(hDlg);
            return (INT_PTR)TRUE;

        case IDM_ABOUT:
            RestoreNormalWindowForMenuCommand(hDlg);
            DialogBox(GetModuleHandle(NULL),
                MAKEINTRESOURCE(IDD_ABOUTBOX),
                hDlg,
                AboutDialogProc);
            return (INT_PTR)TRUE;

        case IDM_EXIT:
            RequestApplicationExit(hDlg);
            return (INT_PTR)TRUE;

        case IDC_BUTTON_COMPACT_RESTORE:
            CompactModeExit(hDlg);
            return (INT_PTR)TRUE;

        case IDC_ST_SETTING:
        {
            RestoreNormalWindowForMenuCommand(hDlg);
            DialogBox(GetModuleHandle(NULL),
                MAKEINTRESOURCE(IDD_DIALOG_SETTING),
                hDlg,
                SettingsDialogProc);
            UpdateLocalPlaybackEffects();

            return (INT_PTR)TRUE;
        }
        case IDC_BUTTON_EQ:
        {
            ShowParametricEqWindow(hDlg);
            return (INT_PTR)TRUE;
        }
        case IDC_BUTTON_REC:
        {
            if (!g_localMode && running.load()) {
                if (g_rec_semafor.load()) {
                    StopRecording();
                }
                else {
                    const auto generation = g_playbackGeneration.load();
                    const std::string track = g_trackMetadataGeneration == generation ?
                        wstring_to_utf8(TrimWide(g_nowPlayingTitle)) : std::string{};
                    if (const auto* station = ActiveStation()) {
                        StartRecording(track, GetRecordingStationName(*station),
                            wstring_to_utf8(g_activeRadio.url), generation);
                    }
                }
                if (const HWND hRec = GetDlgItem(hDlg, IDC_BUTTON_REC)) {
                    InvalidateRect(hRec, nullptr, FALSE);
                }
            }

            return (INT_PTR)TRUE;
        }
        case IDC_BUTTON_PP:
        {
            if (g_localMode && g_localInProgress) {
                g_localInProgress = g_localAutoAdvance = false;
                g_nowPlayingStatus = TrString("status.stopped", L"Остановлено");
                QueuePlaybackRequest({});
                UpdatePlayPauseButtonIcon(hDlg);
                InvalidateLocalTrackRow(hDlg, g_localQueue->Current());
                SyncLocalSeek(hDlg);
                InvalidateNowPlayingBar(hDlg);
            }
            else if (running.load()) {
                StopRecording();
                if (HWND hRec = GetDlgItem(hDlg, IDC_BUTTON_REC)) {
                    InvalidateRect(hRec, nullptr, FALSE);
                }

                StopPlaybackAsync();
                if (IsBrowsingLocalFiles(hDlg)) SetupMainDialogTooltips(hDlg);
            }
            else if (IsBrowsingLocalFiles(hDlg)) {
                if (!g_openLocalFolder.empty()) {
                    const int row = ListView_GetNextItem(GetDlgItem(hDlg, IDC_FOLDER_LIST), -1, LVNI_SELECTED);
                    if (row >= 0) StartLocalRow(hDlg, row);
                    else ResumeQueuedLocalTrack(hDlg);
                }
            }
            else if (g_localMode) {
                ResumeQueuedLocalTrack(hDlg);
            }
            else {
                const int tab = TabCtrl_GetCurSel(GetDlgItem(hDlg, IDC_MAIN_LIST_TABS));
                const int selected = !CompactModeIsActive() && tab == static_cast<int>(MainListTab::Stations)
                    ? ListView_GetNextItem(GetDlgItem(hDlg, IDC_LIST_URL), -1, LVNI_SELECTED) : -1;
                if (selected >= 0) {
                    PlayAtIndex(selected);
                }
                else if (!g_activeRadio.url.empty() && (g_openStationPlaylist.empty() || CompactModeIsActive() ||
                        SameLocalPath(g_activeRadio.playlistPath, g_openStationPlaylist))) {
                    PlayRadioStation(g_activeRadio);
                }
                else {
                    const HWND list = GetDlgItem(hDlg, IDC_LIST_URL);
                    const int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
                    PlayAtIndex(row < 0 ? 0 : row);
                }
            }
            return (INT_PTR)TRUE;
        }
        case IDC_BUTTON_REV:
        case IDC_BUTTON_FORV:
        {
            const int direction = LOWORD(wParam) == IDC_BUTTON_REV ? -1 : 1;
            if (g_localMode) {
                StepLocalTrack(hDlg, direction);
                return TRUE;
            }
            if (!running.load() && IsBrowsingLocalFiles(hDlg)) {
                StepBrowsedLocalTrack(hDlg, direction);
                return TRUE;
            }
            const auto* active = FindRadioPlaylist(g_activeRadio.playlistPath);
            const auto& path = active && active->loaded && !g_activeRadio.url.empty()
                ? g_activeRadio.playlistPath : g_openStationPlaylist;
            if (const auto* entry = FindRadioPlaylist(path); entry && entry->loaded && !entry->stations.empty()) {
                const int count = static_cast<int>(entry->stations.size());
                const int current = FindStationRow(entry->stations, g_activeRadio.url, g_activeRadio.rowHint);
                const int row = current < 0 ? (direction < 0 ? count - 1 : 0) : (current + direction + count) % count;
                PlayRadioStation({ path, entry->stations[row].url, row });
            }

            return (INT_PTR)TRUE;
        }
        case IDC_BUTTON_COMPACT_PREVIOUS:
        case IDC_BUTTON_PREVIOUS_STATION:
        {
            if (g_localMode) {
                ReturnToPlayedLocalTrack(hDlg);
                return TRUE;
            }
            if (!g_previousRadio.url.empty()) PlayRadioStation(g_previousRadio);
            return (INT_PTR)TRUE;
        }
        case IDC_BUTTON_RELOAD_M3U:
        case IDC_PLAYLIST_REFRESH:
        {
            ReloadPlaylistFromM3U();
            return (INT_PTR)TRUE;
        }
        case IDC_PLAYLIST_ADD:
            ChooseStationPlaylist(hDlg);
            return TRUE;
        case IDC_PLAYLIST_BACK:
            OpenStationPlaylist(hDlg, {});
            return TRUE;
        case IDC_FOLDER_ADD:
            ChooseLocalFolder(hDlg);
            return TRUE;
        case IDC_FOLDER_BACK:
            if (!g_openLocalFolder.empty()) {
                if (SameLocalPath(g_openLocalFolder, g_localFolderSelection)) {
                    SetLocalFolderView(hDlg, {});
                }
                else {
                    SetLocalFolderView(hDlg, std::filesystem::path(g_openLocalFolder).parent_path().wstring(),
                        g_openLocalFolder);
                }
            }
            SetFocus(GetDlgItem(hDlg, IDC_FOLDER_LIST));
            return TRUE;
        case IDC_FOLDER_REFRESH:
            if (!g_openLocalFolder.empty() && !g_localFolderLoading) {
                g_localFolderRefreshing = true;
                RequestLocalFolderScan(hDlg, ++g_localFolderRevision, g_openLocalFolder);
            }
            return TRUE;
        case ID_LIST_URL_ADD_STATION:
        {
            AddStationToPlaylist(hDlg);
            return (INT_PTR)TRUE;
        }
        case ID_LIST_URL_SAVE_STATION:
        {
            HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
            int index = hListView ? ListView_GetSelectionMark(hListView) : -1;
            if (hListView && index < 0) {
                index = ListView_GetNextItem(hListView, -1, LVNI_SELECTED);
            }
            SaveStationFromPlaylist(hDlg, index);
            return (INT_PTR)TRUE;
        }
        case ID_LIST_URL_EDIT_STATION:
        {
            HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
            int index = hListView ? ListView_GetSelectionMark(hListView) : -1;
            if (hListView && index < 0) {
                index = ListView_GetNextItem(hListView, -1, LVNI_SELECTED);
            }
            EditStationNameInPlaylist(hDlg, index);
            return (INT_PTR)TRUE;
        }
        case ID_LIST_URL_DELETE_STATION:
        {
            HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
            int index = hListView ? ListView_GetSelectionMark(hListView) : -1;
            if (hListView && index < 0) {
                index = ListView_GetNextItem(hListView, -1, LVNI_SELECTED);
            }
            DeleteStationFromPlaylist(hDlg, index);
            return (INT_PTR)TRUE;
        }
        }
    }
    break;
    case WM_ACTIVATEAPP:
		if (!wParam) {//need redraw after UAC prompt
           SetTimer(hDlg, IDT_COVER_RESTORE, 100, NULL);
 	    }
        else
        {  KillTimer(hDlg, IDT_COVER_RESTORE);
        }
        break;

    case WM_APP_COVER_DOWNLOADED: {
        if (g_localMode || wParam != g_playbackGeneration.load()) return TRUE;
        if (lParam != 0) {
            if (running.load() && g_stationArtworkGeneration == wParam && g_trackMetadataGeneration != wParam &&
                !g_activeRadio.url.empty()) {
                ShowCachedStationArtwork(hDlg, g_activeRadio.url);
            }
        }
        else if (ShowMainArtwork(hDlg, kCurrentTrackCoverFile, CoverArtworkKind::TrackCover, true)) {
            g_displayedStationArtworkUrl.clear();
        }
        return TRUE;
    }
    case WM_APP_STATION_THUMBNAIL:
    {
        const HWND list = GetDlgItem(hDlg, IDC_LIST_URL);
        const auto& playlist = ViewedStations();
        for (auto& result : TakeStationThumbnailResults()) {
            const auto& request = result.request;
            auto& cache = StationThumbnailCache(request.kind);
            auto& entry = cache[request.source];
            if (result.pixels.empty()) {
                if (entry.pixels.empty() && result.retryable) {
                    entry.retryAfter = GetTickCount64() + kStationLogoRetryDelayMs;
                }
                continue;
            }
            // A delayed disk read must not overwrite a newer image from the lookup worker.
            if (entry.freshPlaybackArtwork && !result.freshPlaybackArtwork) continue;
            entry.retryAfter = 0;
            entry.freshPlaybackArtwork = result.freshPlaybackArtwork;
            if (entry.pixels == result.pixels) continue;
            entry.pixels = std::move(result.pixels);
            for (int i = 0; i < static_cast<int>(playlist.size()); ++i) {
                if ((request.kind == StationThumbnailKind::ConfiguredLogo ? playlist[i].logo : playlist[i].url) ==
                    request.source) {
                    InvalidateStationRow(list, i);
                }
            }
        }
        RequestStationThumbnails(list);
        return TRUE;
    }
    case WM_APP_UPDATE_ICON:
    {
        UpdatePlayPauseButtonIcon(hDlg);
    }
    break;
    case WM_CONTEXTMENU:
    {
        HWND hwndCtrl = (HWND)wParam;
        HWND hList = GetDlgItem(hDlg, IDC_LIST2);
        HWND hListView = GetDlgItem(hDlg, IDC_LIST_URL);
        if (hwndCtrl == GetDlgItem(hDlg, IDC_PLAYLIST_LIST)) {
            constexpr UINT add = 1, remove = 2;
            POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            int row = -1;
            if (point.x == -1 && point.y == -1) {
                RECT bounds{};
                GetWindowRect(hwndCtrl, &bounds);
                point = { bounds.left + FluentPx(16), bounds.top + FluentPx(16) };
                row = ListView_GetNextItem(hwndCtrl, -1, LVNI_SELECTED);
            }
            else {
                LVHITTESTINFO hit{};
                hit.pt = point;
                ScreenToClient(hwndCtrl, &hit.pt);
                row = ListView_HitTest(hwndCtrl, &hit);
            }
            const HMENU menu = CreatePopupMenu();
            if (!menu) return TRUE;
            AppendMenuW(menu, MF_STRING, add, Tr("playlists.add", L"Добавить плейлист"));
            const HBITMAP addIcon = CreateMenuGlyphBitmap(hDlg, L"\uE710");
            SetMenuItemBitmapByCommand(menu, add, addIcon);
            HBITMAP removeIcon = nullptr;
            if (row >= 0 && row < static_cast<int>(g_stationPlaylistPaths.size())) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, remove, Tr("folders.remove", L"Убрать из списка"));
                removeIcon = CreateMenuGlyphBitmap(hDlg, L"\uE74D");
                SetMenuItemBitmapByCommand(menu, remove, removeIcon);
            }
            const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, hDlg, nullptr);
            DestroyMenu(menu);
            if (addIcon) DeleteObject(addIcon);
            if (removeIcon) DeleteObject(removeIcon);
            if (command == add) ChooseStationPlaylist(hDlg);
            if (command == remove && row >= 0 && row < static_cast<int>(g_stationPlaylistPaths.size())) {
                if (SameLocalPath(g_lastStationPlaylist, g_stationPlaylistPaths[row])) g_lastStationPlaylist.clear();
                g_stationPlaylistPaths.erase(g_stationPlaylistPaths.begin() + row);
                ListView_SetItemCount(hwndCtrl, static_cast<int>(g_stationPlaylistPaths.size()));
                InvalidateRect(hwndCtrl, nullptr, FALSE);
                SaveAppSettings();
            }
            return TRUE;
        }
        if (hwndCtrl == GetDlgItem(hDlg, IDC_FOLDER_LIST)) {
            ShowLocalFoldersMenu(hDlg, hwndCtrl, { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
            return TRUE;
        }

        if (hwndCtrl == hListView)
        {
            POINT pt;
            pt.x = GET_X_LPARAM(lParam);
            pt.y = GET_Y_LPARAM(lParam);
            int itemIndex = -1;

            if (pt.x == -1 && pt.y == -1) {
                RECT rc;
                GetWindowRect(hListView, &rc);
                pt.x = rc.left + 16;
                pt.y = rc.top + 16;
                itemIndex = ListView_GetSelectionMark(hListView);
            }
            else {
                POINT ptClient = pt;
                ScreenToClient(hListView, &ptClient);

                LVHITTESTINFO hit = {};
                hit.pt = ptClient;
                itemIndex = ListView_HitTest(hListView, &hit);
                if (itemIndex >= 0) {
                    SetFocus(hListView);
                    ListView_SetItemState(hListView, itemIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                    ListView_SetSelectionMark(hListView, itemIndex);
                }
            }

            HMENU hPopup = CreatePopupMenu();
            if (hPopup) {
                AppendMenuW(hPopup, MF_STRING, IDC_BUTTON_RELOAD_M3U, Tr("context.reload_m3u", L"Обновить m3u"));
                HBITMAP hReloadIcon = CreateMenuGlyphBitmap(hDlg, L"\uE72C");
                SetMenuItemBitmapByCommand(hPopup, IDC_BUTTON_RELOAD_M3U, hReloadIcon);

                AppendMenuW(hPopup, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(hPopup, MF_STRING, ID_LIST_URL_ADD_STATION, Tr("context.add_station", L"Добавить станцию"));
                HBITMAP hAddIcon = CreateMenuGlyphBitmap(hDlg, L"\uE710");
                SetMenuItemBitmapByCommand(hPopup, ID_LIST_URL_ADD_STATION, hAddIcon);

                HBITMAP hDeleteIcon = nullptr;
                HBITMAP hSaveIcon = nullptr;
                HBITMAP hEditIcon = nullptr;
                if (itemIndex >= 0) {
                    AppendMenuW(hPopup, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(hPopup, MF_STRING, ID_LIST_URL_EDIT_STATION, Tr("main.station_properties", L"Свойства станции"));
                    hEditIcon = CreateMenuGlyphBitmap(hDlg, L"\uE70F");
                    SetMenuItemBitmapByCommand(hPopup, ID_LIST_URL_EDIT_STATION, hEditIcon);

                    AppendMenuW(hPopup, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(hPopup, MF_STRING, ID_LIST_URL_SAVE_STATION, Tr("context.save_station", L"Сохранить радиостанцию"));
                    hSaveIcon = CreateMenuGlyphBitmap(hDlg, L"\uE74E");
                    SetMenuItemBitmapByCommand(hPopup, ID_LIST_URL_SAVE_STATION, hSaveIcon);

                    AppendMenuW(hPopup, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(hPopup, MF_STRING, ID_LIST_URL_DELETE_STATION, Tr("context.delete_station", L"Удалить станцию"));
                    hDeleteIcon = CreateMenuGlyphBitmap(hDlg, L"\uE74D");
                    SetMenuItemBitmapByCommand(hPopup, ID_LIST_URL_DELETE_STATION, hDeleteIcon);
                }
                TrackPopupMenu(hPopup, TPM_RIGHTBUTTON | TPM_TOPALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hDlg, NULL);
                DestroyMenu(hPopup);

                if (hReloadIcon) DeleteObject(hReloadIcon);
                if (hAddIcon) DeleteObject(hAddIcon);
                if (hEditIcon) DeleteObject(hEditIcon);
                if (hSaveIcon) DeleteObject(hSaveIcon);
                if (hDeleteIcon) DeleteObject(hDeleteIcon);
            }

            return (INT_PTR)TRUE;
        }

        if (hwndCtrl == hList)
        {
            POINT pt;
            pt.x = GET_X_LPARAM(lParam);
            pt.y = GET_Y_LPARAM(lParam);

            POINT ptClient = pt;
            ScreenToClient(hList, &ptClient);

            int itemIndex = (int)SendMessage(hList, LB_ITEMFROMPOINT, 0, MAKELPARAM(ptClient.x, ptClient.y));

            const size_t row = LOWORD(itemIndex);
            if (HIWORD(itemIndex) == 0 && row < g_fluentHistory.size())
            {
                const std::wstring title = g_fluentHistory[row].title;
                SendMessageW(hList, LB_SETCURSEL, row, 0);

                HMENU hMenu = LoadMenu(GetModuleHandle(NULL), MAKEINTRESOURCE(IDR_CONTEXT_MENU));
                if (hMenu)
                {
                    HMENU hSubMenu = GetSubMenu(hMenu, 0);
                    HBITMAP hCopyIcon = CreateMenuGlyphBitmap(hDlg, L"\uE8C8");
                    SetMenuItemBitmapByCommand(hSubMenu, ID_LISTBOX_COPY, hCopyIcon);
                    const UINT command = TrackPopupMenu(hSubMenu,
                        TPM_RIGHTBUTTON | TPM_TOPALIGN | TPM_LEFTALIGN | TPM_RETURNCMD | TPM_NONOTIFY,
                        pt.x, pt.y, 0, hDlg, nullptr);
                    DestroyMenu(hMenu);
                    if (hCopyIcon) DeleteObject(hCopyIcon);
                    if (command == ID_LISTBOX_COPY) CopyHistoryTrackTitle(hDlg, title);
                }
            }
        }

        return (INT_PTR)TRUE;
    }
    break;
    case WM_MEASUREITEM:
    {
        LPMEASUREITEMSTRUCT pMIS = (LPMEASUREITEMSTRUCT)lParam;
        if (pMIS->CtlID == IDC_LIST2)
        {
            pMIS->itemHeight = FluentLargePx(kFluentRowHeight);
            return TRUE;
        }
    }
    break;
    case WM_DRAWITEM:
    {
        LPDRAWITEMSTRUCT pDIS = (LPDRAWITEMSTRUCT)lParam;

        if (CompactModeDrawItem(pDIS)) {
            return TRUE;
        }

        if (pDIS->CtlType == ODT_STATIC) {
            switch (pDIS->CtlID) {
            case IDC_FOLDER_LABEL:
            case IDC_PLAYLIST_LABEL:
                DrawFluentBrowseLabel(pDIS);
                return TRUE;
            case IDC_STATIC_NOW_PLAYING_BAR:
                DrawFluentStatusBar(pDIS);
                return TRUE;
            case IDC_STATIC_IMG: {
                FillFluentRect(pDIS->hDC, pDIS->rcItem, g_fluent.paper);
                FillFluentShape(pDIS->hDC, pDIS->rcItem, kCoverPlaceholderFill, FluentPx(kFluentMediaCornerRadius));
                DrawUiIcon(pDIS->hDC, pDIS->rcItem, kCoverPlaceholderGlyph[0], FluentLargePx(16), kCoverPlaceholderInk);
                if (g_fluentGdiToken) {
                    Gdiplus::Graphics graphics(pDIS->hDC);
                    PaintCoverTrackLabels(graphics, pDIS->rcItem.right, pDIS->rcItem.bottom);
                }
                return TRUE;
            }
            }
        }

        if (pDIS->CtlType == ODT_BUTTON && DrawFluentTransportButton(pDIS)) return TRUE;
        if (pDIS->CtlType == ODT_LISTBOX && pDIS->CtlID == IDC_LIST2) {
            // Defer native owner-draw requests to the buffered WM_PAINT.
            InvalidateRect(pDIS->hwndItem, &pDIS->rcItem, FALSE);
            return TRUE;
        }
    }
    break;
    case WM_PAINT:
    {
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint(hDlg, &ps);    

        if (CompactModeIsActive()) {
            CompactModeDrawChrome(hDlg, hdc);
        }
        else {
            DrawFluentChrome(hDlg, hdc);
            RECT cover = {}, dirty = {};
            GetWindowRect(GetDlgItem(hDlg, IDC_STATIC_IMG), &cover);
            MapWindowPoints(HWND_DESKTOP, hDlg, reinterpret_cast<POINT*>(&cover), 2);
            if (IntersectRect(&dirty, &cover, &ps.rcPaint)) redrawCoverImage(hDlg);
        }

		EndPaint(hDlg, &ps);    
        
        return TRUE;
    }
    break;
    case WM_NOTIFY:
    {
        LPNMHDR lpnm = (LPNMHDR)lParam;
        if (lpnm->idFrom == IDC_PLAYLIST_LIST) {
            if (lpnm->code == NM_CLICK) {
                ActivateStationPlaylistRow(hDlg, reinterpret_cast<NMITEMACTIVATE*>(lParam)->iItem);
                return TRUE;
            }
            if (lpnm->code == LVN_GETDISPINFOW) {
                auto& item = reinterpret_cast<NMLVDISPINFOW*>(lParam)->item;
                const auto row = static_cast<size_t>(item.iItem);
                if ((item.mask & LVIF_TEXT) && item.pszText && item.cchTextMax > 0 && row < g_stationPlaylistPaths.size()) {
                    const auto name = std::filesystem::path(g_stationPlaylistPaths[row]).filename().wstring();
                    lstrcpynW(item.pszText, name.c_str(), item.cchTextMax);
                }
                return TRUE;
            }
            if (lpnm->code == LVN_GETINFOTIPW) {
                auto* tip = reinterpret_cast<NMLVGETINFOTIPW*>(lParam);
                const auto row = static_cast<size_t>(tip->iItem);
                if (tip->cchTextMax > 0 && row < g_stationPlaylistPaths.size()) {
                    lstrcpynW(tip->pszText, g_stationPlaylistPaths[row].c_str(), tip->cchTextMax);
                }
                return TRUE;
            }
        }
        if (lpnm->idFrom == IDC_LIST_URL && lpnm->code == LVN_ITEMCHANGED) {
            const auto* change = reinterpret_cast<const NMLISTVIEW*>(lParam);
            if ((change->uChanged & LVIF_STATE) && (change->uNewState & LVIS_SELECTED) && change->iItem >= 0) {
                if (auto* entry = FindRadioPlaylist(g_openStationPlaylist); entry && entry->loaded &&
                    change->iItem < static_cast<int>(entry->stations.size())) {
                    entry->selectedUrl = entry->stations[change->iItem].url;
                }
            }
        }
        if (lpnm->idFrom == IDC_MAIN_LIST_TABS && lpnm->code == TCN_SELCHANGE) {
            ShowMainTabContent(hDlg);
            SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, 0);
            return TRUE;
        }
        if (lpnm->idFrom == IDC_FOLDER_LIST) {
            if (lpnm->code == LVN_ITEMCHANGED || lpnm->code == LVN_ODSTATECHANGED) {
                const DWORD previous = lpnm->code == LVN_ITEMCHANGED ?
                    reinterpret_cast<const NMLISTVIEW*>(lParam)->uOldState :
                    reinterpret_cast<const NMLVODSTATECHANGE*>(lParam)->uOldState;
                const DWORD next = lpnm->code == LVN_ITEMCHANGED ?
                    reinterpret_cast<const NMLISTVIEW*>(lParam)->uNewState :
                    reinterpret_cast<const NMLVODSTATECHANGE*>(lParam)->uNewState;
                if ((previous ^ next) & LVIS_SELECTED) {
                    if (g_localInProgress) InvalidateLocalTrackRow(hDlg, g_localQueue->Current());
                    if (!g_localSeek.syncPending) {
                        g_localSeek.syncPending = PostMessageW(hDlg, WM_APP_LOCAL_WAVEFORM, 1, 0) != FALSE;
                    }
                }
            }
            if (lpnm->code == NM_DBLCLK) {
                ActivateLocalRow(hDlg, reinterpret_cast<NMITEMACTIVATE*>(lParam)->iItem);
                return TRUE;
            }
            if (lpnm->code == LVN_GETINFOTIPW) {
                auto* tip = reinterpret_cast<NMLVGETINFOTIPW*>(lParam);
                const auto row = static_cast<size_t>(tip->iItem);
                const wchar_t* path = nullptr;
                if (g_openLocalFolder.empty() && row < g_localFolders.size()) path = g_localFolders[row].c_str();
                else if (row < g_localRows.size()) path = g_localRows[row].path.c_str();
                if (path && tip->cchTextMax > 0) lstrcpynW(tip->pszText, path, tip->cchTextMax);
                return TRUE;
            }
            if (lpnm->code == LVN_GETDISPINFOW) {
                auto& item = reinterpret_cast<NMLVDISPINFOW*>(lParam)->item;
                if ((item.mask & LVIF_TEXT) && item.pszText && item.cchTextMax > 0) {
                    const auto row = static_cast<size_t>(item.iItem);
                    std::wstring text;
                    if (g_openLocalFolder.empty() && row < g_localFolders.size()) {
                        text = g_localFolders[row];
                    }
                    else if (row < g_localRows.size()) {
                        const auto& local = g_localRows[row];
                        text = local.info.title.empty() ? local.name : local.info.title;
                    }
                    lstrcpynW(item.pszText, text.c_str(), item.cchTextMax);
                }
                return TRUE;
            }
        }
        if (lpnm->code == NM_CUSTOMDRAW) {
            auto* custom = reinterpret_cast<NMCUSTOMDRAW*>(lParam);
            if (lpnm->idFrom == IDC_BUTTON_VOLUME && custom->dwDrawStage == CDDS_PREPAINT) {
                DrawFluentVolume(lpnm->hwndFrom, custom->hdc);
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_SKIPDEFAULT);
                return TRUE;
            }
        }
        if (lpnm->code == NM_DBLCLK && lpnm->idFrom == IDC_LIST_URL)
        {
            LPNMITEMACTIVATE lpnmia = (LPNMITEMACTIVATE)lParam;
            if (lpnmia->iItem != -1)
            {
                PlayAtIndex(lpnmia->iItem);
                
            }
        }

        SetWindowLongPtr(hDlg, DWLP_MSGRESULT, CDRF_DODEFAULT);
        return TRUE;
       
    }
    break;
    case WM_APP_RECORDING_STATE_CHANGED:
        if (HWND hRec = GetDlgItem(hDlg, IDC_BUTTON_REC)) {
            InvalidateRect(hRec, nullptr, FALSE);
        }
        return TRUE;
    case WM_APP_PLAYBACK_ERROR:
    {
        unsigned long messageGeneration = static_cast<unsigned long>(wParam);
        if (messageGeneration != g_playbackGeneration.load()) {
			//LogToUI("Received outdated playback error message, ignoring.");
            return (INT_PTR)TRUE;
        }

        StopRecording();
        if (HWND hRec = GetDlgItem(hDlg, IDC_BUTTON_REC)) {
            InvalidateRect(hRec, nullptr, FALSE);
        }
        //перезагрузка
        int current_trying = 0;
        if ((int)lParam > 0) {
            if (reconnect_attempts < MAX_RECONNECT_ATTEMPTS) {
                current_trying = ++reconnect_attempts;
            }
            else {
                current_trying = 0;
            }
        }

        StopPlayback(current_trying <= 0);
        //LogToUI("Playback error occurred. Attempting to reconnect... Try #" + std::to_string(current_trying));
        if (current_trying > 0) {
            PostFfmpegStatus(
                TrString("status.reconnect_attempt_prefix", L"Переподключение... попытка ") +
                std::to_wstring(current_trying) +
                TrString("status.reconnect_attempt_middle", L" из ") +
                std::to_wstring(MAX_RECONNECT_ATTEMPTS));

            PlayRadioStation(g_activeRadio, false);
        }
        else {
            reconnect_attempts = 0;
            PostFfmpegStatus(TrString("status.stream_unavailable_timeout", L"Поток недоступен / таймаут подключения"));
            UpdatePlayPauseButtonIcon(hDlg);
        }
        return (INT_PTR)TRUE;
    }
    break;
    case WM_APP_ELAPSED_TIME:
    {
        if (g_localMode) return 0;
        int total_sec = static_cast<int>(wParam);
        if (total_sec <= 0) {
            g_nowPlayingElapsed.clear();
            g_limiterRiderStatus.clear();
            g_lufsNormalizerStatus.clear();
            if (!running.load()) {
                g_nowPlayingStreamInfo.clear();
            }
        }
        else {
            int h = total_sec / 3600;
            int m = (total_sec % 3600) / 60;
            int s = total_sec % 60;

            wchar_t time_buf[16];
            if (h > 0) {
                swprintf_s(time_buf, L"%d:%02d:%02d", h, m, s);
            }
            else {
                swprintf_s(time_buf, L"%02d:%02d", m, s);
            }

            g_nowPlayingElapsed = time_buf;
            if (running.load() &&
                !g_suppressFfmpegDecoderLog.load() &&
                g_audioStreamInfoAllowed.load() &&
                !g_nowPlayingStreamInfo.empty() &&
                IsTransientPlaybackStatus(g_nowPlayingStatus)) {
                g_nowPlayingStatus.clear();
            }
        }

        InvalidateNowPlayingBar(hDlg);
        return 0;
    }

    case WM_APP_TRAY_ICON:
    {
        switch (LOWORD(lParam))
        {
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case WM_LBUTTONDBLCLK:
            RestoreMainWindow(hDlg);
            return (INT_PTR)TRUE;

        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            ShowTrayContextMenu(hDlg);
            return (INT_PTR)TRUE;
        }
        break;
    }

    case WM_APP_RESTORE_FROM_SINGLE_INSTANCE:
        RestoreMainWindow(hDlg);
        return (INT_PTR)TRUE;

    case WM_CLOSE:
        RequestApplicationExit(hDlg);
        return (INT_PTR)TRUE;

    case WM_DESTROY:
    {
        StopRecording();
        QueuePlaybackRequest({});
        if (g_playbackControlThread.joinable()) g_playbackControlThread.join();
        ShutdownLocalLibrary();
        RemoveTrayIcon(hDlg);
        if (g_hTrackToast) {
            DestroyWindow(g_hTrackToast);
            g_hTrackToast = nullptr;
        }

        StopStationPlaylistWorkers(hDlg);
        SaveAppSettings();
        StopCoverArtworkWorkers();

        for (HFONT font : { hListboxFont,
            g_hFluentSmallFont, g_hFluentListHeadingFont,
            g_hFluentHistoryTimeFont, g_hFluentStationNameFont, g_hFluentVolumeFont,
            g_hCompactTextFont }) {
            if (font) DeleteObject(font);
        }
        if (g_hMediaRowHeightImageList) {
            ImageList_Destroy(g_hMediaRowHeightImageList);
            g_hMediaRowHeightImageList = nullptr;
        }
        if (g_hCatalogRowHeightImageList) {
            ImageList_Destroy(g_hCatalogRowHeightImageList);
            g_hCatalogRowHeightImageList = nullptr;
        }
        for (HBRUSH brush : { g_hbrBlack, g_hFluentPaper }) {
            if (brush) DeleteObject(brush);
        }
        g_hFluentPaper = nullptr;
        for (HICON icon : { g_hFluentFolderIcon, g_hFluentPlaylistIcon }) {
            if (icon) DestroyIcon(icon);
        }
        g_hFluentFolderIcon = nullptr;
        g_hFluentPlaylistIcon = nullptr;
        g_hVolumeButton = nullptr;

        StopMetadataTimer();

        FinishPendingRecordings();

        cleanupSDL();
        if (g_fluentGdiToken) {
            Gdiplus::GdiplusShutdown(g_fluentGdiToken);
            g_fluentGdiToken = 0;
        }

        // находится в cover_art.cpp
        SaveCoverCacheIndex();
                          

        EndDialog(hDlg, 0);

        break;
    }
    }
    return (INT_PTR)FALSE;
}

void PlaybackControlFunction(std::string url, unsigned long playbackGeneration) {
    StopPlayback();

    // Do not clear cancellation after the UI has queued a newer source.
    std::lock_guard commandLock(ControlVectorMutex);
    if (playbackGeneration != g_playbackGeneration.load()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_ffmpegStatusMutex);
        g_lastFfmpegStatusRaw.clear();
        g_lastFfmpegLogRaw.clear();
    }
    g_audioStreamInfoAllowed.store(false);

    if (url.empty()) {
        return; // мало ли?
    }
	//глобальное url - на всякий случай.
    g_currentUrl = url;

    running.store(true);
    g_quit_flag.store(false);

    g_playbackThread = std::thread([url_str = std::string(url), playbackGeneration]() {

		g_playbackThreadRunning.store(true);
        struct PlaybackThreadRunningGuard {
            ~PlaybackThreadRunningGuard() {
                g_playbackThreadRunning.store(false);
            }
        } playbackThreadRunningGuard;

        if (playbackGeneration != g_playbackGeneration.load() || g_quit_flag.load()) {
            running.store(false);
            return;
        }

        const char* radioUrl = url_str.c_str();
        std::wstring statusUrl = utf8_to_wstring(url_str);
        if (statusUrl.size() > 96) {
            statusUrl = statusUrl.substr(0, 96) + L"...";
        }
        if (reconnect_attempts > 0) {
            PostFfmpegStatus(
                TrString("status.reconnect_url_prefix", L"Переподключение к URL (") +
                statusUrl +
                TrString("status.reconnect_url_middle", L"), попытка ") +
                std::to_wstring(reconnect_attempts) +
                TrString("status.reconnect_attempt_middle", L" из ") +
                std::to_wstring(MAX_RECONNECT_ATTEMPTS));
        }
        else {
            PostFfmpegStatus(
                TrString("status.connect_url_prefix", L"Подключение к URL (") +
                statusUrl +
                TrString("status.connect_url_suffix", L")"));
        }

        formatCtx = avformat_alloc_context();
        if (!formatCtx) {
            LogToUI("FFmpeg open: avformat_alloc_context failed");
            PostFfmpegStatus(TrString("status.avformat_alloc_error", L"FFmpeg: ошибка avformat_alloc_context()"));
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        formatCtx->interrupt_callback.callback = interrupt_callback;
        formatCtx->interrupt_callback.opaque = &g_quit_flag;

        AVDictionary* options = nullptr;

        // 1. Заголовки и User-Agent 
        av_dict_set(&options, "user_agent", kRadioUserAgent, 0);
        av_dict_set(&options, "headers", "Icy-MetaData: 1\r\n", 0);

        // 2. Таймаут установки соединения (в микросекундах). 
        // 5000000 = 5 секунд. Даем время на подключение к серверу.
        av_dict_set(&options, "timeout", "5000000", 0);

        // 3. Таймаут чтения/записи (очень важно для радио!). 
        // Если сервер перестанет присылать данные (зависнет), FFmpeg через 10 секунд выдаст ошибку.
        av_dict_set(&options, "rw_timeout", "10000000", 0);

        // 4. Размер буфера. Для высокоскоростного (например, 320kbps MP3 или FLAC) 
        // потока 64KB маловато. Ставим 1MB, чтобы сглаживать скачки сети.
        av_dict_set(&options, "buffer_size", "1048576", 0); // 1024 KB

        // 5. Ускорение старта (Fast Start). Радио — это live-поток, нам не нужно анализировать 
        // несколько секунд, чтобы понять формат. Ограничиваем время анализа 1-2 секундами.
        av_dict_set(&options, "analyzeduration", "1500000", 0); // 1.5 сек

        // Не включаем внутренний FFmpeg reconnect: после смены VPN/маршрута
        // старый AVFormatContext может продолжать отдавать рваный поток.
        // Переподключением управляет внешний путь WM_APP_PLAYBACK_ERROR.

        PostFfmpegStatus(TrString("status.reading_stream_headers", L"Чтение заголовков потока..."));

        int openRet = avformat_open_input(&formatCtx, radioUrl, nullptr, &options);
        if (openRet < 0) {
            LogToUI("FFmpeg open: avformat_open_input failed: " + av_error_string(openRet) +
                " (" + std::to_string(openRet) + "), url=" + url_str);
            av_dict_free(&options);

            if (reconnect_attempts < MAX_RECONNECT_ATTEMPTS) {
                PostFfmpegStatus(TrString("status.ffmpeg_timeout", L"FFmpeg: таймаут сети / ожидание переподключения"));

                for (int i = 0; i < 50 && !g_quit_flag.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if (g_quit_flag.load() || playbackGeneration != g_playbackGeneration.load()) {
                    return;
                }
                PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 1);
            }
            else {
                reconnect_attempts = 0;
                PostFfmpegStatus(TrString("status.connection_attempts_exceeded", L"Поток недоступен: превышено число попыток подключения"));
                PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            }
            return;
        }

        formatCtx->flags |= AVFMT_FLAG_NONBLOCK;
        av_dict_free(&options);

        PostFfmpegStatus(TrString("status.analyzing_stream", L"Анализ потока и определение формата..."));
        int streamInfoRet = avformat_find_stream_info(formatCtx, nullptr);
        if (streamInfoRet < 0) {
            LogToUI("FFmpeg open: avformat_find_stream_info failed: " +
                av_error_string(streamInfoRet) + " (" + std::to_string(streamInfoRet) + ")");
            avformat_close_input(&formatCtx);
            PostFfmpegStatus(TrString("status.stream_header_read_error", L"Ошибка чтения заголовков потока"));
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        if (formatCtx->iformat && formatCtx->iformat->name) {
            PostFfmpegStatus(TrString("status.demuxer_prefix", L"Используемый демультиплексер: ") + utf8_to_wstring(formatCtx->iformat->name));
        }

        int audioStreamIndex = av_find_best_stream(formatCtx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (audioStreamIndex < 0) {
            LogToUI("FFmpeg open: av_find_best_stream(audio) failed: " +
                av_error_string(audioStreamIndex) + " (" + std::to_string(audioStreamIndex) + ")");
            avformat_close_input(&formatCtx);
            PostFfmpegStatus(TrString("status.audio_stream_not_found", L"Не найден аудиопоток"));
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        const AVCodecParameters* audioCodecPar = formatCtx->streams[audioStreamIndex]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(audioCodecPar->codec_id);
        if (!codec) {
            LogToUI("FFmpeg open: avcodec_find_decoder failed for codec_id=" +
                std::to_string(audioCodecPar->codec_id));
            avformat_close_input(&formatCtx);
            PostFfmpegStatus(TrString("status.audio_stream_not_found", L"Не найден аудиопоток"));
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }
        codecCtx = avcodec_alloc_context3(codec);
        if (!codecCtx) {
            LogToUI("FFmpeg open: avcodec_alloc_context3 failed");
            avformat_close_input(&formatCtx);
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        int codecParamRet = avcodec_parameters_to_context(codecCtx, formatCtx->streams[audioStreamIndex]->codecpar);
        if (codecParamRet < 0) {
            LogToUI("FFmpeg open: avcodec_parameters_to_context failed: " +
                av_error_string(codecParamRet) + " (" + std::to_string(codecParamRet) + ")");
            avcodec_free_context(&codecCtx);
            avformat_close_input(&formatCtx);
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        int codecOpenRet = avcodec_open2(codecCtx, codec, nullptr);
        if (codecOpenRet < 0) {
            LogToUI("FFmpeg open: avcodec_open2 failed: " +
                av_error_string(codecOpenRet) + " (" + std::to_string(codecOpenRet) + ")");
            avcodec_free_context(&codecCtx);
            avformat_close_input(&formatCtx);
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        IAudioClient* audioClient = nullptr;
        IAudioRenderClient* renderClient = nullptr;
        WAVEFORMATEX* pwfx = nullptr;
        UINT32 bufferFrameCount = 0;

        if (FAILED(InitWASAPI(audioClient, renderClient, pwfx, bufferFrameCount))) {
            PostFfmpegStatus(TrString("status.audio_output_init_error", L"Ошибка инициализации аудиовывода"));
            avcodec_free_context(&codecCtx);
            avformat_close_input(&formatCtx);
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }


        SwrContext* swr = InitSwResample(codecCtx, pwfx);
        if (!swr && !CanBypassSwResample(codecCtx, pwfx)) {
            LogToUI("FFmpeg open: InitSwResample failed and bypass is not possible");
            PostFfmpegStatus(TrString("status.resampler_init_error", L"Ошибка инициализации ресемплера"));
            CoTaskMemFree(pwfx);
            if (renderClient) renderClient->Release();
            if (audioClient) {

                audioClient->Release();
            }
            avcodec_free_context(&codecCtx);
            avformat_close_input(&formatCtx);
            PostMessage(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            return;
        }

        filterGraph = avfilter_graph_alloc();

        AVChannelLayout filter_layout = {};

        if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* wfex = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx);
            if (av_channel_layout_from_mask(&filter_layout, wfex->dwChannelMask) < 0) {
                av_channel_layout_default(&filter_layout, pwfx->nChannels);
            }
        }
        else {
            av_channel_layout_default(&filter_layout, pwfx->nChannels);
        }

        uint64_t channel_mask = 0;
        if (filter_layout.order == AV_CHANNEL_ORDER_NATIVE) {
            channel_mask = filter_layout.u.mask;
        }

        if (channel_mask == 0) {
            av_channel_layout_uninit(&filter_layout);
            av_channel_layout_default(&filter_layout, pwfx->nChannels);
            channel_mask = filter_layout.u.mask;
        }

        filter_abuf = nullptr;
        filter_aeq = nullptr;
        filter_avol = nullptr;
        filter_asink = nullptr;

        int filterRet = init_audio_filter_graph(filterGraph, AV_SAMPLE_FMT_FLTP, pwfx->nSamplesPerSec, channel_mask, current_volume.load(), &filter_abuf, &filter_aeq, &filter_avol, &filter_asink);
        if (filterRet < 0) {
            LogToUI("FFmpeg open: init_audio_filter_graph failed: " +
                av_error_string(filterRet) + " (" + std::to_string(filterRet) + ")");
            avfilter_graph_free(&filterGraph);
            filterGraph = nullptr;
            filter_abuf = nullptr;
            filter_aeq = nullptr;
            filter_avol = nullptr;
            filter_asink = nullptr;
        }
        av_channel_layout_uninit(&filter_layout);

        audioClient->Start();

        StartMetadataTimer();
        update_stream_metadata();

        InitShowCQT();

        PlaybackLoop(formatCtx, codecCtx, audioStreamIndex, audioClient, renderClient, bufferFrameCount, pwfx, swr, radioUrl, playbackGeneration);

        CleanupShowCQT();

        swr_free(&swr);

        });
    

}

void StartPlaybackThread(const char* url) {
    if (!url || strlen(url) == 0) return;
    QueuePlaybackRequest({ PlaybackRequestKind::Radio, 0, url });
}

static unsigned long QueuePlaybackRequest(PlaybackRequest request)
{
    unsigned long generation;
    {
        std::lock_guard<std::mutex> lock(ControlVectorMutex);
        generation = g_playbackGeneration.fetch_add(1) + 1;
        request.generation = generation;
        g_quit_flag.store(true);
        CancelLocalPlaybackWorker();
        g_controlVector.push_back(std::move(request));

        if (g_controlThreadRunning.load()) {
            return generation;
        }

        g_controlThreadRunning.store(true);
    }
   
    if (g_playbackControlThread.joinable()) {
        g_playbackControlThread.join();
    }

    g_playbackControlThread = std::thread([]() {

        for (;;) {
            PlaybackRequest pending;

            {
                std::lock_guard<std::mutex> lock(ControlVectorMutex);
                if (g_controlVector.empty()) {
                    g_controlThreadRunning.store(false);
                    return;
                }

                pending = std::move(g_controlVector.back());
                g_controlVector.pop_back();
                for (const auto& discarded : g_controlVector) {
                    if (discarded.localCoverDialog)
                        PostMessageW(discarded.localCoverDialog, WM_APP_LOCAL_COVER_STOPPED, discarded.generation, -1);
                }
                g_controlVector.clear();
            }

            const auto stopped = StopLocalPlaybackWorker(pending.kind == PlaybackRequestKind::Local);
            if (pending.kind == PlaybackRequestKind::Radio) {
                PlaybackControlFunction(std::move(pending.url), pending.generation);
            }
            else {
                StopPlayback();
                std::lock_guard commandLock(ControlVectorMutex);
                if (pending.kind == PlaybackRequestKind::Local &&
                    pending.generation == g_playbackGeneration.load()) {
                    StartLocalPlaybackWorker(g_hMainWnd, std::move(pending.path), pending.generation,
                        pending.startMs, pending.retainTrackInfo, std::move(pending.preGain));
                }
                if (pending.localCoverDialog) {
                    const auto position = stopped.generation == pending.stopTargetGeneration
                        ? stopped.positionMs : pending.startMs;
                    PostMessageW(pending.localCoverDialog, WM_APP_LOCAL_COVER_STOPPED, pending.generation,
                        pending.generation == g_playbackGeneration.load() ? static_cast<LPARAM>(position) : -1);
                }
            }
        }

        });
    return generation;
}


void StopPlayback(bool resetDisplayedBitrate) {
    std::lock_guard<std::mutex> lock(g_stopPlaybackMutex);

    const bool hasPlaybackState =
        running.load() ||
        g_playbackThread.joinable() ||
        codecCtx != nullptr ||
        formatCtx != nullptr ||
        filterGraph != nullptr;

    if (!hasPlaybackState) {
        return;
    }

    g_quit_flag.store(true);
    running.store(false);

    PostMessageW(g_hMainWnd, WM_APP_ELAPSED_TIME, 0, 0);

    PostFfmpegStatus(TrString("status.stopped", L"Остановлено"));

    StopMetadataTimer();
    ResetMetadataCaches(resetDisplayedBitrate);

    if (g_playbackThread.joinable()) {
        if (g_playbackThread.get_id() != std::this_thread::get_id()) {
            g_playbackThread.join();
        }
    }

    if (codecCtx) {
        avcodec_free_context(&codecCtx);
        codecCtx = nullptr;
    }
    if (formatCtx) {
        avformat_close_input(&formatCtx);
        formatCtx = nullptr;
    }
    if (filterGraph) {
        avfilter_graph_free(&filterGraph);
        filterGraph = nullptr;
    }

    g_playbackThreadRunning.store(false);
}

static void StopPlaybackAsync() {
    QueuePlaybackRequest({});
    running.store(false);

    PostMessageW(g_hMainWnd, WM_APP_ELAPSED_TIME, 0, 0);
    PostFfmpegStatus(TrString("status.stopped", L"Остановлено"));

}
