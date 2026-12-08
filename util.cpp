#include "util.h"
#include "audio_dsp.h"
#include "local_play.h"
#include "cover_art.h"
#include "eq_window.h"
#include "IRPFFmpeg.h"
#include "file_recording.h"
#include "language_manager.h"
#include "metadata_decode.h"
#include "resource.h"
#include <fstream>
#include <string>
#include <vector>
#include <locale>
#include <codecvt>
#include <wininet.h>
#include <avrt.h>
#include <iomanip>
#include <iostream>
#include <libavutil/mathematics.h> // Для av_rescale_ts
#include <filesystem>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <regex>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cwctype>
#include <commctrl.h>
#include <gdiplus.h>
#include <chrono>
#include <utility>

#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "avrt.lib")

#ifndef ID_TIMER_METADATA
#define ID_TIMER_METADATA 4
#endif

// Globals for SDL
static SDL_Window* gWindow = NULL;
static SDL_Renderer* gRenderer = NULL;
static SDL_Texture* gTexture = NULL;
static SDL_Rect gCoverContentRect = { 0, 0, 0, 0 };
static CoverArtworkKind g_coverArtworkKind = CoverArtworkKind::TrackCover;
static constexpr bool kTrimLightCoverMargins = false;
static std::atomic<COLORREF> g_fluentSurfaceColor{ RGB(250, 251, 252) };

struct FluentCornerMask {
    SDL_Texture* texture = nullptr;
    int radius = 0;
    COLORREF color = CLR_INVALID;
};

static FluentCornerMask g_coverCorners;
struct CoverComposite {
    SDL_Texture* texture = nullptr;
    int width = 0;
    int height = 0;
    int radius = 0;
    COLORREF background = CLR_INVALID;
};
static CoverComposite g_coverComposite;
static std::atomic<bool> g_coverCompositeDirty{ false };

static int SDLCALL OnCoverRenderReset(void*, SDL_Event* event)
{
    if (event->type == SDL_RENDER_TARGETS_RESET || event->type == SDL_RENDER_DEVICE_RESET) {
        g_coverCompositeDirty.store(true, std::memory_order_relaxed);
    }
    return 0;
}

// ShowCQT context
static SDL_Window* showcqt_window = nullptr;
static SDL_Renderer* showcqt_renderer = nullptr;
static SDL_Texture* showcqt_texture = nullptr;
static AVFilterGraph* showcqt_filter_graph = nullptr;
static AVFilterContext* showcqt_buffersrc = nullptr;
static AVFilterContext* showcqt_buffersink = nullptr;
static AVFrame* showcqt_frame = nullptr;
static std::mutex showcqt_mutex;
static std::vector<float> showcqt_audio_buffer;
static size_t showcqt_audio_read_pos = 0;
static std::atomic<bool> showcqt_processing_enabled{ true };
static std::atomic<SpectrumStyle> showcqt_style{ SpectrumStyle::Segments };
static std::atomic<bool> showcqt_compact_mode{ false };
std::atomic<bool> showcqt_running{ false };
std::thread showcqt_thread;

int showcqt_sample_rate = 44100;

static constexpr int SHOWCQT_VIS_CHANNELS = 2;
static constexpr int SHOWCQT_BUFFER_FRAMES = 24;

static SDL_Rect DetectCoverContentRect(SDL_Surface* surface)
{
    SDL_Rect fullRect = { 0, 0, surface ? surface->w : 0, surface ? surface->h : 0 };
    if (!kTrimLightCoverMargins || !surface || surface->w < 32 || surface->h < 32) {
        return fullRect;
    }

    SDL_Surface* scanSurface = SDL_ConvertSurfaceFormat(surface, SDL_PIXELFORMAT_ARGB8888, 0);
    if (!scanSurface) {
        return fullRect;
    }

    const bool mustUnlock = SDL_MUSTLOCK(scanSurface) != 0;
    if (mustUnlock && SDL_LockSurface(scanSurface) != 0) {
        SDL_FreeSurface(scanSurface);
        return fullRect;
    }

    const int width = scanSurface->w;
    const int height = scanSurface->h;
    const int maxHorizontalInset = (std::max)(1, width / 8);
    const int maxVerticalInset = (std::max)(1, height / 8);
    const int requiredLightRowPixels = (width * 98 + 99) / 100;
    const int requiredLightColumnPixels = (height * 98 + 99) / 100;

    auto isLightPixel = [scanSurface](int x, int y) {
        const Uint8* rowBytes = static_cast<const Uint8*>(scanSurface->pixels) + y * scanSurface->pitch;
        const Uint32 pixel = reinterpret_cast<const Uint32*>(rowBytes)[x];
        Uint8 r = 0;
        Uint8 g = 0;
        Uint8 b = 0;
        SDL_GetRGB(pixel, scanSurface->format, &r, &g, &b);
        return r >= 235 && g >= 235 && b >= 235;
    };

    auto isLightRow = [&](int y) {
        int lightPixels = 0;
        for (int x = 0; x < width; ++x) {
            if (isLightPixel(x, y)) {
                ++lightPixels;
            }
        }
        return lightPixels >= requiredLightRowPixels;
    };

    auto isLightColumn = [&](int x) {
        int lightPixels = 0;
        for (int y = 0; y < height; ++y) {
            if (isLightPixel(x, y)) {
                ++lightPixels;
            }
        }
        return lightPixels >= requiredLightColumnPixels;
    };

    int top = 0;
    while (top < maxVerticalInset && isLightRow(top)) {
        ++top;
    }
    int bottom = 0;
    while (bottom < maxVerticalInset && isLightRow(height - 1 - bottom)) {
        ++bottom;
    }
    int left = 0;
    while (left < maxHorizontalInset && isLightColumn(left)) {
        ++left;
    }
    int right = 0;
    while (right < maxHorizontalInset && isLightColumn(width - 1 - right)) {
        ++right;
    }

    if (mustUnlock) {
        SDL_UnlockSurface(scanSurface);
    }
    SDL_FreeSurface(scanSurface);

    const int detectedEdges =
        (top > 0 ? 1 : 0) +
        (bottom > 0 ? 1 : 0) +
        (left > 0 ? 1 : 0) +
        (right > 0 ? 1 : 0);
    const int contentWidth = width - left - right;
    const int contentHeight = height - top - bottom;
    if (detectedEdges < 2 || contentWidth <= 0 || contentHeight <= 0) {
        return fullRect;
    }

    return SDL_Rect{ left, top, contentWidth, contentHeight };
}

static void PostUiWideMessage(UINT msg, const std::wstring& text)
{
    if (!g_hMainWnd) {
        return;
    }

    auto* payload = new std::wstring(text);
    if (!PostMessageW(g_hMainWnd, msg, 0, (LPARAM)payload)) {
        delete payload;
    }
}



// Функция для преобразования строки UTF-8 в wstring
std::wstring utf8_to_wstring(const std::string& str) {
    if (str.empty()) {
        return std::wstring();
    }
    int size_needed = MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), NULL, 0);
    std::wstring wstrTo(size_needed, 0);
    MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), &wstrTo[0], size_needed);
    return wstrTo;
}

std::string wstring_to_utf8(const std::wstring& wstr)
{
    if (wstr.empty()) return std::string();
    int size_needed = WideCharToMultiByte(CP_UTF8, 0, &wstr[0], (int)wstr.size(), NULL, 0, NULL, NULL);
    std::string strTo(size_needed, 0);
    WideCharToMultiByte(CP_UTF8, 0, &wstr[0], (int)wstr.size(), &strTo[0], size_needed, NULL, NULL);
    return strTo;
}

std::string url_encode(const std::string& value) {
    std::string escaped;
    // Reserve memory (every character is encoded to 3 bytes)
    escaped.reserve(value.length() * 3);

    for (unsigned char c : value) {
        // Strict ASCII check to avoid locale-dependent issues with isalnum()
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            escaped += static_cast<char>(c);
        }
        else {
            // Fast hex conversion using a lookup table
            const char hex_chars[] = "0123456789ABCDEF";
            escaped += '%';
            escaped += hex_chars[c >> 4];
            escaped += hex_chars[c & 0x0F];
        }
    }

    return escaped;
}

std::wstring url_decode(const std::wstring& str) {
    std::wstring result;
    result.reserve(str.length());
    for (std::size_t i = 0; i < str.length(); ++i) {
        if (str[i] == '%') {
            if (i + 2 < str.length()) {
                std::wstring hex = str.substr(i + 1, 2);
                try {
                    wchar_t decoded_char = static_cast<wchar_t>(std::stoul(hex, nullptr, 16));
                    result += decoded_char;
                }
                catch (...) {
                    // invalid hex sequence, append as is
                    result += str[i];
                }
                i += 2;
            }
            else {
                result += str[i];
            }
        }
        else if (str[i] == '+') {
            result += ' ';
        }
        else {
            result += str[i];
        }
    }
    return result;
}

HRESULT download_file(const std::wstring& url, const std::wstring& file_path, int timeout, size_t maxBytes) {
    HINTERNET hInternet = InternetOpen(L"WinAmp/5.0", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInternet) {
        return E_FAIL;
    }

    // WinINet connect timeout must be configured before InternetOpenUrl.
    InternetSetOption(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOption(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOption(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));

    const DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_SECURE |
        (maxBytes ? INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_CACHE_WRITE : 0);
    HINTERNET hConnect = InternetOpenUrl(hInternet, url.c_str(), NULL, 0, flags, 0);
    if (!hConnect) {
        InternetCloseHandle(hInternet);
        return E_FAIL;
    }

    HANDLE hFile = CreateFile(file_path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        InternetCloseHandle(hConnect);
        InternetCloseHandle(hInternet);
        return E_FAIL;
    }

    char buffer[4096];
    DWORD bytesRead = 0;
    DWORD bytesWritten;
    HRESULT hr = S_OK;
    size_t totalBytes = 0;
    const ULONGLONG started = GetTickCount64();

    for (;;) {
        if (!InternetReadFile(hConnect, buffer, sizeof(buffer), &bytesRead)) {
            hr = E_FAIL;
            break;
        }
        if (bytesRead == 0) break;
        if (maxBytes && (bytesRead > maxBytes - totalBytes || GetTickCount64() - started > 8000)) {
            hr = E_FAIL;
            break;
        }
        if (!WriteFile(hFile, buffer, bytesRead, &bytesWritten, NULL) || bytesRead != bytesWritten) {
            hr = E_FAIL;
            break;
        }
        totalBytes += bytesRead;
    }

    CloseHandle(hFile);
    InternetCloseHandle(hConnect);
    InternetCloseHandle(hInternet);

    return hr;
}

std::string av_error_string(int errnum) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(errnum, errbuf, sizeof(errbuf));
    return std::string(errbuf);
}

static void LogFfmpegPlaybackError(const char* context, int errnum)
{
    LogToUI(std::string("FFmpeg PlaybackLoop: ") + context + " failed: " +
        av_error_string(errnum) + " (" + std::to_string(errnum) + ")");
}

static bool ShouldLogLimitedError(int& counter, int limit = 8)
{
    if (counter < limit) {
        ++counter;
        return true;
    }

    return false;
}

static std::mutex g_stableAudioInputProfileMutex;
static std::string g_stableAudioInputProfileUrl;
static int g_stableAudioInputSampleRate = 0;
static AVSampleFormat g_stableAudioInputSampleFormat = AV_SAMPLE_FMT_NONE;
static AVChannelLayout g_stableAudioInputLayout = {};

static bool CopyStableAudioInputProfileForUrl(const char* url,
    int& sampleRate,
    AVSampleFormat& sampleFormat,
    AVChannelLayout& layout)
{
    if (!url || !*url) return false;

    std::lock_guard<std::mutex> lock(g_stableAudioInputProfileMutex);
    if (g_stableAudioInputProfileUrl != url ||
        g_stableAudioInputSampleRate <= 0 ||
        g_stableAudioInputSampleFormat == AV_SAMPLE_FMT_NONE ||
        g_stableAudioInputLayout.nb_channels <= 0) {
        return false;
    }

    AVChannelLayout copiedLayout = {};
    if (av_channel_layout_copy(&copiedLayout, &g_stableAudioInputLayout) < 0) {
        return false;
    }

    sampleRate = g_stableAudioInputSampleRate;
    sampleFormat = g_stableAudioInputSampleFormat;
    layout = copiedLayout;
    return true;
}

static void StoreStableAudioInputProfileForUrl(const char* url,
    int sampleRate,
    AVSampleFormat sampleFormat,
    const AVChannelLayout& layout)
{
    if (!url || !*url ||
        sampleRate <= 0 ||
        sampleFormat == AV_SAMPLE_FMT_NONE ||
        layout.nb_channels <= 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_stableAudioInputProfileMutex);
    AVChannelLayout copiedLayout = {};
    if (av_channel_layout_copy(&copiedLayout, &layout) < 0) {
        return;
    }

    av_channel_layout_uninit(&g_stableAudioInputLayout);
    g_stableAudioInputProfileUrl = url;
    g_stableAudioInputSampleRate = sampleRate;
    g_stableAudioInputSampleFormat = sampleFormat;
    g_stableAudioInputLayout = copiedLayout;
}

// Helper function to write a wstring to a binary stream
void write_wstring(std::ofstream& ofs, const std::wstring& ws) {
    size_t len = ws.length();
    ofs.write(reinterpret_cast<const char*>(&len), sizeof(len));
    ofs.write(reinterpret_cast<const char*>(ws.c_str()), len * sizeof(wchar_t));
}

// Helper function to read a wstring from a binary stream
std::wstring read_wstring(std::ifstream& ifs) {
    size_t len = 0;
    ifs.read(reinterpret_cast<char*>(&len), sizeof(len));
    if (ifs.gcount() != sizeof(len)) {
        // Handle error or EOF
        return L"";
    }
    std::vector<wchar_t> buffer(len);
    ifs.read(reinterpret_cast<char*>(buffer.data()), len * sizeof(wchar_t));
    if (ifs.gcount() != len * sizeof(wchar_t)) {
        // Handle error or short read
        return L"";
    }
    return std::wstring(buffer.begin(), buffer.end());
}

static bool read_wstring_limited(std::ifstream& ifs, std::wstring& value, size_t maxLen)
{
    size_t len = 0;
    ifs.read(reinterpret_cast<char*>(&len), sizeof(len));
    if (ifs.fail() || ifs.gcount() != sizeof(len) || len > maxLen) {
        return false;
    }

    std::vector<wchar_t> buffer(len);
    if (len > 0) {
        ifs.read(reinterpret_cast<char*>(buffer.data()), len * sizeof(wchar_t));
        if (ifs.fail() || ifs.gcount() != static_cast<std::streamsize>(len * sizeof(wchar_t))) {
            return false;
        }
    }

    value.assign(buffer.begin(), buffer.end());
    return true;
}


static constexpr char kPlaylistIcyFlagsMagic[] = "ICYF001";
static constexpr char kLufsGainNormalizerMagic[] = "LUFS001";
static constexpr char kCompactAlwaysOnTopMagic[] = "COTP001";
static constexpr char kParametricEqMagic[] = "PEQ5001";
static constexpr char kCompactWithoutSpectrumMagic[] = "CNSP001";
static constexpr char kCompactWindowPositionMagic[] = "CPOS001";
static constexpr char kSpectrumStyleMagic[] = "SPCT001";
static constexpr char kStationTracksMagic[] = "STRK001";
static constexpr char kLocalFoldersMagic[] = "FLDR001";
static constexpr char kLastLocalFolderMagic[] = "LLOC001";
static constexpr char kStationPlaylistCatalogMagic[] = "M3UC001";
static constexpr char kLocalPreGainMagic[] = "LRGN001"; // Keep the existing local normalization preference.
static constexpr char kMainBrowseStateMagic[] = "MBRV001";
static constexpr size_t kStationTrackMaxChars = 1024;
static constexpr uint32_t kMaxSavedPlaylistStations = 32768;
static constexpr int kLegacyParametricEqBandCount = 5;
static constexpr int kFiveKhzBandIndex = 3;

static void WriteStationPlaylistCatalog(std::ofstream& ofs, const StationPlaylistCatalog& catalog)
{
    ofs.write(kStationPlaylistCatalogMagic, sizeof(kStationPlaylistCatalogMagic));
    write_wstring(ofs, catalog.lastOpened);
    write_wstring(ofs, catalog.lastRadioPlaylist);
    write_wstring(ofs, catalog.lastRadioUrl.substr(0, kLocalMaxPathChars));
    const auto playlistCount = static_cast<uint32_t>(catalog.entries.size());
    ofs.write(reinterpret_cast<const char*>(&playlistCount), sizeof(playlistCount));
    for (const auto& entry : catalog.entries) {
        write_wstring(ofs, entry.path);
        write_wstring(ofs, entry.selectedUrl.substr(0, kLocalMaxPathChars));
        uint32_t stationCount = 0;
        const auto countPosition = ofs.tellp();
        ofs.write(reinterpret_cast<const char*>(&stationCount), sizeof(stationCount));
        for (const auto& station : entry.stations) {
            if (stationCount == kMaxSavedPlaylistStations) break;
            if (station.url.empty() || station.url.size() > kLocalMaxPathChars ||
                (!station.disable_name_icy && station.lastTrack.title.empty() && station.lastTrack.artist.empty())) continue;
            write_wstring(ofs, station.url);
            const uint8_t manualName = station.disable_name_icy;
            ofs.write(reinterpret_cast<const char*>(&manualName), sizeof(manualName));
            write_wstring(ofs, station.lastTrack.title.substr(0, kStationTrackMaxChars));
            write_wstring(ofs, station.lastTrack.artist.substr(0, kStationTrackMaxChars));
            ++stationCount;
        }
        const auto endPosition = ofs.tellp();
        ofs.seekp(countPosition);
        ofs.write(reinterpret_cast<const char*>(&stationCount), sizeof(stationCount));
        ofs.seekp(endPosition);
    }
}

static void ReadStationPlaylistCatalog(std::ifstream& ifs, StationPlaylistCatalog& catalog)
{
    char magic[sizeof(kStationPlaylistCatalogMagic)] = {};
    StationPlaylistCatalog saved;
    uint32_t playlistCount = 0;
    if (!ifs.read(magic, sizeof(magic)) ||
        memcmp(magic, kStationPlaylistCatalogMagic, sizeof(magic)) != 0 ||
        !read_wstring_limited(ifs, saved.lastOpened, kLocalMaxPathChars) ||
        !read_wstring_limited(ifs, saved.lastRadioPlaylist, kLocalMaxPathChars) ||
        !read_wstring_limited(ifs, saved.lastRadioUrl, kLocalMaxPathChars) ||
        !ifs.read(reinterpret_cast<char*>(&playlistCount), sizeof(playlistCount)) ||
        playlistCount > kMaxStationPlaylists) return;
    for (uint32_t i = 0; i < playlistCount; ++i) {
        SavedStationPlaylist entry;
        uint32_t stationCount = 0;
        if (!read_wstring_limited(ifs, entry.path, kLocalMaxPathChars) ||
            !read_wstring_limited(ifs, entry.selectedUrl, kLocalMaxPathChars) ||
            !ifs.read(reinterpret_cast<char*>(&stationCount), sizeof(stationCount)) ||
            stationCount > kMaxSavedPlaylistStations) return;
        for (uint32_t row = 0; row < stationCount; ++row) {
            PlaylistItem station;
            uint8_t manualName = 0;
            if (!read_wstring_limited(ifs, station.url, kLocalMaxPathChars) ||
                !ifs.read(reinterpret_cast<char*>(&manualName), sizeof(manualName)) || manualName > 1 ||
                !read_wstring_limited(ifs, station.lastTrack.title, kStationTrackMaxChars) ||
                !read_wstring_limited(ifs, station.lastTrack.artist, kStationTrackMaxChars)) return;
            station.disable_name_icy = manualName != 0;
            entry.stations.push_back(std::move(station));
        }
        saved.entries.push_back(std::move(entry));
    }
    saved.configured = true;
    catalog = std::move(saved);
}

static void WriteMainBrowseState(std::ofstream& ofs, const MainBrowseState& state)
{
    ofs.write(kMainBrowseStateMagic, sizeof(kMainBrowseStateMagic));
    const auto tab = static_cast<uint8_t>(state.tab);
    ofs.write(reinterpret_cast<const char*>(&tab), sizeof(tab));
    for (const auto* path : { &state.stationPlaylist, &state.localFolder, &state.localTrack }) {
        write_wstring(ofs, path->size() <= kLocalMaxPathChars ? *path : std::wstring{});
    }
}

static std::optional<MainBrowseState> ReadMainBrowseState(std::ifstream& ifs)
{
    char magic[sizeof(kMainBrowseStateMagic)] = {};
    uint8_t tab = 0;
    if (!ifs.read(magic, sizeof(magic)) ||
        memcmp(magic, kMainBrowseStateMagic, sizeof(magic)) != 0 ||
        !ifs.read(reinterpret_cast<char*>(&tab), sizeof(tab)) ||
        tab > static_cast<uint8_t>(MainListTab::Folders)) return std::nullopt;
    MainBrowseState state;
    state.tab = static_cast<MainListTab>(tab);
    for (auto* path : { &state.stationPlaylist, &state.localFolder, &state.localTrack }) {
        if (!read_wstring_limited(ifs, *path, kLocalMaxPathChars) ||
            path->find(L'\0') != std::wstring::npos) return std::nullopt;
    }
    if (!state.localFolder.empty()) {
        const auto folder = std::filesystem::path(state.localFolder).lexically_normal().make_preferred();
        if (folder.is_absolute()) state.localFolder = folder.native();
        else state.localFolder.clear();
    }
    if (!state.localTrack.empty()) {
        const auto track = std::filesystem::path(state.localTrack).lexically_normal().make_preferred();
        if (!state.localFolder.empty() && SameLocalPath(track.parent_path().native(), state.localFolder)) {
            state.localTrack = track.native();
        }
        else state.localTrack.clear();
    }
    return state;
}

void savePlaylistToDat(const std::wstring& filename, const std::vector<PlaylistItem>& playlist, int selectedIndex,
    const StationPlaylistCatalog& catalog, const MainBrowseState& browseState) {
    std::ofstream ofs(filename, std::ios::binary);
    if (!ofs.is_open()) {
        return;
    }

    size_t count = playlist.size();
    ofs.write(reinterpret_cast<const char*>(&count), sizeof(count));

    for (const auto& item : playlist) {
        write_wstring(ofs, item.name);
        write_wstring(ofs, item.url);
    }

    ofs.write(reinterpret_cast<const char*>(&selectedIndex), sizeof(selectedIndex));

	//equlizer settings can be saved here
    float vol = current_volume.load();
    ofs.write(reinterpret_cast<const char*>(&vol), sizeof(vol));
	float eq_gain = current_eq_gain.load();
	ofs.write(reinterpret_cast<const char*>(&eq_gain), sizeof(eq_gain));
	float eq_gain_bass = current_eq_gain_bass.load();
	ofs.write(reinterpret_cast<const char*>(&eq_gain_bass), sizeof(eq_gain_bass));
    //flack or mp3 settings can be saved here
    ofs.write(reinterpret_cast<const char*>(&rec_is_flac), sizeof(rec_is_flac));
    ofs.write(reinterpret_cast<const char*>(&g_enableStereoWidth), sizeof(g_enableStereoWidth));
    bool obsoleteAutoVolume = false;
    ofs.write(reinterpret_cast<const char*>(&obsoleteAutoVolume), sizeof(obsoleteAutoVolume));
    ofs.write(reinterpret_cast<const char*>(&g_stereoWidthPercent), sizeof(g_stereoWidthPercent));
    ofs.write(reinterpret_cast<const char*>(&g_enableExciter), sizeof(g_enableExciter));
    ofs.write(reinterpret_cast<const char*>(&g_enableSpeechIntelligibilityCompressor), sizeof(g_enableSpeechIntelligibilityCompressor));
    ofs.write(reinterpret_cast<const char*>(&g_enableLimiterGainRider), sizeof(g_enableLimiterGainRider));
    ofs.write(reinterpret_cast<const char*>(&g_enableDeepBass), sizeof(g_enableDeepBass));
    ofs.write(reinterpret_cast<const char*>(&g_minimizeToTray), sizeof(g_minimizeToTray));
    ofs.write(reinterpret_cast<const char*>(&g_showTrackToast), sizeof(g_showTrackToast));
    ofs.write(reinterpret_cast<const char*>(&g_trackToastPositionSaved), sizeof(g_trackToastPositionSaved));
    ofs.write(reinterpret_cast<const char*>(&g_trackToastX), sizeof(g_trackToastX));
    ofs.write(reinterpret_cast<const char*>(&g_trackToastY), sizeof(g_trackToastY));
    write_wstring(ofs, g_languageId);

    ofs.write(kPlaylistIcyFlagsMagic, sizeof(kPlaylistIcyFlagsMagic));
    size_t flagsCount = playlist.size();
    ofs.write(reinterpret_cast<const char*>(&flagsCount), sizeof(flagsCount));
    for (const auto& item : playlist) {
        ofs.write(reinterpret_cast<const char*>(&item.disable_name_icy), sizeof(item.disable_name_icy));
    }

    ofs.write(kLufsGainNormalizerMagic, sizeof(kLufsGainNormalizerMagic));
    ofs.write(reinterpret_cast<const char*>(&g_enableLufsGainNormalizer), sizeof(g_enableLufsGainNormalizer));

    ofs.write(kCompactAlwaysOnTopMagic, sizeof(kCompactAlwaysOnTopMagic));
    ofs.write(reinterpret_cast<const char*>(&g_compactModeAlwaysOnTop), sizeof(g_compactModeAlwaysOnTop));

    ofs.write(kParametricEqMagic, sizeof(kParametricEqMagic));
    int eqBandCount = kParametricEqBandCount;
    ofs.write(reinterpret_cast<const char*>(&eqBandCount), sizeof(eqBandCount));
    for (int band = 0; band < kParametricEqBandCount; ++band) {
        float gainDb = g_parametricEqGainDb[band].load();
        float q = g_parametricEqQ[band].load();
        ofs.write(reinterpret_cast<const char*>(&gainDb), sizeof(gainDb));
        ofs.write(reinterpret_cast<const char*>(&q), sizeof(q));
    }

    ofs.write(kCompactWithoutSpectrumMagic, sizeof(kCompactWithoutSpectrumMagic));
    ofs.write(reinterpret_cast<const char*>(&g_compactModeWithoutSpectrum), sizeof(g_compactModeWithoutSpectrum));

    ofs.write(kCompactWindowPositionMagic, sizeof(kCompactWindowPositionMagic));
    ofs.write(reinterpret_cast<const char*>(&g_compactModePositionSaved), sizeof(g_compactModePositionSaved));
    ofs.write(reinterpret_cast<const char*>(&g_compactModeX), sizeof(g_compactModeX));
    ofs.write(reinterpret_cast<const char*>(&g_compactModeY), sizeof(g_compactModeY));

    ofs.write(kSpectrumStyleMagic, sizeof(kSpectrumStyleMagic));
    const auto spectrumStyle = static_cast<uint8_t>(GetShowCQTStyle());
    ofs.write(reinterpret_cast<const char*>(&spectrumStyle), sizeof(spectrumStyle));

    ofs.write(kStationTracksMagic, sizeof(kStationTracksMagic));
    for (const auto& station : playlist) {
        write_wstring(ofs, station.lastTrack.title.substr(0, kStationTrackMaxChars));
        write_wstring(ofs, station.lastTrack.artist.substr(0, kStationTrackMaxChars));
    }
    ofs.write(kLocalFoldersMagic, sizeof(kLocalFoldersMagic));
    const auto folderCount = static_cast<uint32_t>((std::min)(g_localFolders.size(),
        static_cast<size_t>(kLocalMaxFolders)));
    ofs.write(reinterpret_cast<const char*>(&folderCount), sizeof(folderCount));
    for (uint32_t i = 0; i < folderCount; ++i) write_wstring(ofs, g_localFolders[i]);
    ofs.write(kLastLocalFolderMagic, sizeof(kLastLocalFolderMagic));
    write_wstring(ofs, g_lastLocalFolder);
    WriteStationPlaylistCatalog(ofs, catalog);
    ofs.write(kLocalPreGainMagic, sizeof(kLocalPreGainMagic));
    const uint8_t localPreGain = g_enableLocalPreGain;
    ofs.write(reinterpret_cast<const char*>(&localPreGain), sizeof(localPreGain));
    WriteMainBrowseState(ofs, browseState);
}

bool loadPlaylistFromDat(const std::wstring& filename, std::vector<PlaylistItem>& playlist, int& selectedIndex,
    StationPlaylistCatalog& catalog, std::optional<MainBrowseState>& browseState) {
    catalog = {};
    browseState.reset();
    g_localFolders.clear();
    g_lastLocalFolder.clear();
    std::ifstream ifs(filename, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    size_t count = 0;
    ifs.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (ifs.fail() || ifs.gcount() != sizeof(count)) {
        return false; // Failed to read count
    }

    playlist.clear();
    playlist.reserve(count);

    for (size_t i = 0; i < count; ++i) {
        PlaylistItem item;
        item.name = read_wstring(ifs);
        item.url = read_wstring(ifs);
        if (ifs.fail()) {
            return false; // Failed while reading strings
        }
        playlist.push_back(item);
    }

    ifs.read(reinterpret_cast<char*>(&selectedIndex), sizeof(selectedIndex));
    if (ifs.fail()) {
        selectedIndex = -1; // set to invalid if read fails
        return false;
    }

    // Older settings without a pre-gain block retain their original playback behavior.
    g_enableLocalPreGain = false;

	//equlizer settings can be loaded here
	float vol = 60.0f;
	ifs.read(reinterpret_cast<char*>(&vol), sizeof(vol));
	current_volume.store(vol);
	float eq_gain = 12.0f;
	ifs.read(reinterpret_cast<char*>(&eq_gain), sizeof(eq_gain));
	current_eq_gain.store(eq_gain);
	float eq_gain_bass = 3.0f;
	ifs.read(reinterpret_cast<char*>(&eq_gain_bass), sizeof(eq_gain_bass));
	current_eq_gain_bass.store(eq_gain_bass);
    StoreParametricEqBand(0, eq_gain_bass, g_parametricEqQ[0].load());
    StoreParametricEqBand(kParametricEqBandCount - 1, eq_gain, g_parametricEqQ[kParametricEqBandCount - 1].load());
	//flack or mp3 settings can be loaded here
    ifs.read(reinterpret_cast<char*>(&rec_is_flac), sizeof(rec_is_flac));

    bool stereoWidth = g_enableStereoWidth;
    ifs.read(reinterpret_cast<char*>(&stereoWidth), sizeof(stereoWidth));
    if (!ifs.fail()) {
        g_enableStereoWidth = stereoWidth;
    }
    else {
        ifs.clear();
    }

    bool obsoleteAutoVolume = false;
    ifs.read(reinterpret_cast<char*>(&obsoleteAutoVolume), sizeof(obsoleteAutoVolume));
    if (ifs.fail()) {
        ifs.clear();
    }

    int stereoWidthPercent = g_stereoWidthPercent;
    ifs.read(reinterpret_cast<char*>(&stereoWidthPercent), sizeof(stereoWidthPercent));
    if (!ifs.fail()) {
        if (stereoWidthPercent < 0) stereoWidthPercent = 0;
        if (stereoWidthPercent > 100) stereoWidthPercent = 100;
        g_stereoWidthPercent = stereoWidthPercent;
    }
    else {
        ifs.clear();
    }

    bool exciter = g_enableExciter;
    ifs.read(reinterpret_cast<char*>(&exciter), sizeof(exciter));
    if (!ifs.fail()) {
        g_enableExciter = exciter;
    }
    else {
        ifs.clear();
    }

    bool speechIntelligibilityCompressor = g_enableSpeechIntelligibilityCompressor;
    ifs.read(reinterpret_cast<char*>(&speechIntelligibilityCompressor), sizeof(speechIntelligibilityCompressor));
    if (!ifs.fail()) {
        g_enableSpeechIntelligibilityCompressor = speechIntelligibilityCompressor;
    }
    else {
        ifs.clear();
    }

    bool limiterGainRider = g_enableLimiterGainRider;
    ifs.read(reinterpret_cast<char*>(&limiterGainRider), sizeof(limiterGainRider));
    if (!ifs.fail()) {
        g_enableLimiterGainRider = limiterGainRider;
    }
    else {
        ifs.clear();
    }

    bool deepBass = g_enableDeepBass;
    ifs.read(reinterpret_cast<char*>(&deepBass), sizeof(deepBass));
    if (!ifs.fail()) {
        g_enableDeepBass = deepBass;
    }
    else {
        ifs.clear();
    }

    bool minimizeToTray = g_minimizeToTray;
    ifs.read(reinterpret_cast<char*>(&minimizeToTray), sizeof(minimizeToTray));
    if (!ifs.fail()) {
        g_minimizeToTray = minimizeToTray;
    }
    else {
        ifs.clear();
    }

    bool showTrackToast = g_showTrackToast;
    ifs.read(reinterpret_cast<char*>(&showTrackToast), sizeof(showTrackToast));
    if (!ifs.fail()) {
        g_showTrackToast = showTrackToast;
    }
    else {
        ifs.clear();
    }

    bool trackToastPositionSaved = g_trackToastPositionSaved;
    ifs.read(reinterpret_cast<char*>(&trackToastPositionSaved), sizeof(trackToastPositionSaved));
    if (!ifs.fail()) {
        g_trackToastPositionSaved = trackToastPositionSaved;
    }
    else {
        ifs.clear();
    }

    int trackToastX = g_trackToastX;
    ifs.read(reinterpret_cast<char*>(&trackToastX), sizeof(trackToastX));
    if (!ifs.fail()) {
        g_trackToastX = trackToastX;
    }
    else {
        ifs.clear();
    }

    int trackToastY = g_trackToastY;
    ifs.read(reinterpret_cast<char*>(&trackToastY), sizeof(trackToastY));
    if (!ifs.fail()) {
        g_trackToastY = trackToastY;
    }
    else {
        ifs.clear();
    }

    std::wstring languageId;
    if (read_wstring_limited(ifs, languageId, 64)) {
        g_languageId = languageId;
    }
    else {
        ifs.clear();
    }

    char flagsMagic[sizeof(kPlaylistIcyFlagsMagic)] = {};
    ifs.read(flagsMagic, sizeof(flagsMagic));
    if (!ifs.fail() && memcmp(flagsMagic, kPlaylistIcyFlagsMagic, sizeof(kPlaylistIcyFlagsMagic)) == 0) {
        size_t flagsCount = 0;
        ifs.read(reinterpret_cast<char*>(&flagsCount), sizeof(flagsCount));
        if (!ifs.fail()) {
            const size_t readCount = (std::min)(flagsCount, playlist.size());
            for (size_t i = 0; i < readCount; ++i) {
                bool disableNameIcy = false;
                ifs.read(reinterpret_cast<char*>(&disableNameIcy), sizeof(disableNameIcy));
                if (ifs.fail()) {
                    break;
                }
                playlist[i].disable_name_icy = disableNameIcy;
            }

            for (size_t i = readCount; i < flagsCount && !ifs.fail(); ++i) {
                bool ignored = false;
                ifs.read(reinterpret_cast<char*>(&ignored), sizeof(ignored));
            }
        }
    }
    if (ifs.fail()) {
        ifs.clear();
    }

    char lufsMagic[sizeof(kLufsGainNormalizerMagic)] = {};
    ifs.read(lufsMagic, sizeof(lufsMagic));
    if (!ifs.fail() && memcmp(lufsMagic, kLufsGainNormalizerMagic, sizeof(kLufsGainNormalizerMagic)) == 0) {
        bool lufsGainNormalizer = g_enableLufsGainNormalizer;
        ifs.read(reinterpret_cast<char*>(&lufsGainNormalizer), sizeof(lufsGainNormalizer));
        if (!ifs.fail()) {
            g_enableLufsGainNormalizer = lufsGainNormalizer;
        }
    }
    if (ifs.fail()) {
        ifs.clear();
    }

    char compactAlwaysOnTopMagic[sizeof(kCompactAlwaysOnTopMagic)] = {};
    ifs.read(compactAlwaysOnTopMagic, sizeof(compactAlwaysOnTopMagic));
    if (!ifs.fail() && memcmp(compactAlwaysOnTopMagic, kCompactAlwaysOnTopMagic, sizeof(kCompactAlwaysOnTopMagic)) == 0) {
        bool compactAlwaysOnTop = g_compactModeAlwaysOnTop;
        ifs.read(reinterpret_cast<char*>(&compactAlwaysOnTop), sizeof(compactAlwaysOnTop));
        if (!ifs.fail()) {
            g_compactModeAlwaysOnTop = compactAlwaysOnTop;
        }
    }
    if (ifs.fail()) {
        ifs.clear();
    }

    char parametricEqMagic[sizeof(kParametricEqMagic)] = {};
    ifs.read(parametricEqMagic, sizeof(parametricEqMagic));
    if (!ifs.fail() && memcmp(parametricEqMagic, kParametricEqMagic, sizeof(kParametricEqMagic)) == 0) {
        int eqBandCount = 0;
        ifs.read(reinterpret_cast<char*>(&eqBandCount), sizeof(eqBandCount));
        if (!ifs.fail()) {
            for (int band = 0; band < eqBandCount; ++band) {
                float gainDb = 0.0f;
                float q = 1.0f;
                ifs.read(reinterpret_cast<char*>(&gainDb), sizeof(gainDb));
                ifs.read(reinterpret_cast<char*>(&q), sizeof(q));
                if (ifs.fail()) {
                    break;
                }
                int targetBand = band;
                if (eqBandCount == kLegacyParametricEqBandCount &&
                    kParametricEqBandCount == 6 &&
                    band >= kFiveKhzBandIndex) {
                    ++targetBand;
                }
                if (targetBand < kParametricEqBandCount) {
                    StoreParametricEqBand(targetBand, gainDb, q);
                }
            }
        }
    }
    if (ifs.fail()) {
        ifs.clear();
    }

    char compactWithoutSpectrumMagic[sizeof(kCompactWithoutSpectrumMagic)] = {};
    ifs.read(compactWithoutSpectrumMagic, sizeof(compactWithoutSpectrumMagic));
    if (!ifs.fail() && memcmp(compactWithoutSpectrumMagic, kCompactWithoutSpectrumMagic, sizeof(kCompactWithoutSpectrumMagic)) == 0) {
        bool compactWithoutSpectrum = g_compactModeWithoutSpectrum;
        ifs.read(reinterpret_cast<char*>(&compactWithoutSpectrum), sizeof(compactWithoutSpectrum));
        if (!ifs.fail()) {
            g_compactModeWithoutSpectrum = compactWithoutSpectrum;
        }
    }
    if (ifs.fail()) {
        ifs.clear();
    }

    char compactWindowPositionMagic[sizeof(kCompactWindowPositionMagic)] = {};
    ifs.read(compactWindowPositionMagic, sizeof(compactWindowPositionMagic));
    if (!ifs.fail() &&
        memcmp(compactWindowPositionMagic, kCompactWindowPositionMagic, sizeof(kCompactWindowPositionMagic)) == 0) {
        bool compactModePositionSaved = g_compactModePositionSaved;
        int compactModeX = g_compactModeX;
        int compactModeY = g_compactModeY;
        ifs.read(reinterpret_cast<char*>(&compactModePositionSaved), sizeof(compactModePositionSaved));
        ifs.read(reinterpret_cast<char*>(&compactModeX), sizeof(compactModeX));
        ifs.read(reinterpret_cast<char*>(&compactModeY), sizeof(compactModeY));
        if (!ifs.fail()) {
            g_compactModePositionSaved = compactModePositionSaved;
            g_compactModeX = compactModeX;
            g_compactModeY = compactModeY;
        }
    }
    if (ifs.fail()) {
        ifs.clear();
    }

    char spectrumMagic[sizeof(kSpectrumStyleMagic)] = {};
    if (ifs.read(spectrumMagic, sizeof(spectrumMagic)) &&
        memcmp(spectrumMagic, kSpectrumStyleMagic, sizeof(spectrumMagic)) == 0) {
        uint8_t style = 0;
        if (ifs.read(reinterpret_cast<char*>(&style), sizeof(style)) &&
            (style == static_cast<uint8_t>(SpectrumStyle::Segments) ||
             style == static_cast<uint8_t>(SpectrumStyle::Fire))) {
            SetShowCQTStyle(static_cast<SpectrumStyle>(style));
        }
    }

    char stationTracksMagic[sizeof(kStationTracksMagic)] = {};
    if (ifs.read(stationTracksMagic, sizeof(stationTracksMagic)) &&
        memcmp(stationTracksMagic, kStationTracksMagic, sizeof(stationTracksMagic)) == 0) {
        for (auto& station : playlist) {
            StationTrack track;
            if (!read_wstring_limited(ifs, track.title, kStationTrackMaxChars) ||
                !read_wstring_limited(ifs, track.artist, kStationTrackMaxChars)) break;
            station.lastTrack = std::move(track);
        }
    }

    char foldersMagic[sizeof(kLocalFoldersMagic)] = {};
    uint32_t folderCount = 0;
    if (ifs.read(foldersMagic, sizeof(foldersMagic)) &&
        memcmp(foldersMagic, kLocalFoldersMagic, sizeof(foldersMagic)) == 0 &&
        ifs.read(reinterpret_cast<char*>(&folderCount), sizeof(folderCount)) &&
        folderCount <= kLocalMaxFolders) {
        std::vector<std::wstring> folders;
        for (uint32_t i = 0; i < folderCount; ++i) {
            std::wstring path;
            if (!read_wstring_limited(ifs, path, kLocalMaxPathChars)) return true;
            if (path.empty() || path.find(L'\0') != std::wstring::npos ||
                !std::filesystem::path(path).is_absolute()) continue;
            if (std::none_of(folders.begin(), folders.end(),
                [&](const auto& folder) { return SameLocalPath(folder, path); })) {
                folders.push_back(std::move(path));
            }
        }
        g_localFolders = std::move(folders);

        char lastFolderMagic[sizeof(kLastLocalFolderMagic)] = {};
        std::wstring path;
        if (!ifs.read(lastFolderMagic, sizeof(lastFolderMagic)) ||
            memcmp(lastFolderMagic, kLastLocalFolderMagic, sizeof(lastFolderMagic)) != 0 ||
            !read_wstring_limited(ifs, path, kLocalMaxPathChars)) return true;
        if (!path.empty() &&
            path.find(L'\0') == std::wstring::npos && std::filesystem::path(path).is_absolute()) {
            g_lastLocalFolder = std::filesystem::path(path).lexically_normal().make_preferred().wstring();
        }
        ReadStationPlaylistCatalog(ifs, catalog);
        char preGainMagic[sizeof(kLocalPreGainMagic)] = {};
        uint8_t enabled = 0;
        if (catalog.configured && ifs.read(preGainMagic, sizeof(preGainMagic)) &&
            memcmp(preGainMagic, kLocalPreGainMagic, sizeof(preGainMagic)) == 0 &&
            ifs.read(reinterpret_cast<char*>(&enabled), sizeof(enabled))) {
            g_enableLocalPreGain = enabled == 1;
            browseState = ReadMainBrowseState(ifs);
        }
    }

    return true;
}

static std::string TrimAscii(std::string value)
{
    auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };

    value.erase(value.begin(),
        std::find_if(value.begin(), value.end(), notSpace));
    value.erase(
        std::find_if(value.rbegin(), value.rend(), notSpace).base(),
        value.end());

    return value;
}

static bool IsSupportedPlaylistUrl(const std::string& url)
{
    if (url.empty()) return false;

    const size_t colon = url.find(':');
    if (colon == std::string::npos || colon == 0) return false;

    std::string scheme = url.substr(0, colon);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    static const char* kSchemes[] = {
        "http", "https", "mms", "mmsh", "mmst", "rtsp", "icy"
    };

    bool supported = false;
    for (const char* allowed : kSchemes) {
        if (scheme == allowed) {
            supported = true;
            break;
        }
    }
    if (!supported) return false;

    if (url.size() <= colon + 3) return false;
    if (url.compare(colon + 1, 2, "//") != 0) return false;

    const std::string remainder = url.substr(colon + 3);
    if (remainder.empty()) return false;
    if (remainder[0] == '/' || remainder[0] == '.') return false;

    for (unsigned char ch : url) {
        if (std::iscntrl(ch)) return false;
    }

    return true;
}

static std::wstring TryLoadStationNameFromIcy(const std::string& url)
{
    if (!IsSupportedPlaylistUrl(url)) return L"";

    HINTERNET hInternet = InternetOpenA(
        kRadioUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!hInternet) return L"";

    DWORD timeout = 1500;
    InternetSetOptionA(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOptionA(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOptionA(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));

    const char* requestHeaders = "Icy-MetaData: 1\r\n";
    HINTERNET hUrl = InternetOpenUrlA(
        hInternet,
        url.c_str(),
        requestHeaders,
        -1,
        INTERNET_FLAG_NO_CACHE_WRITE |
        INTERNET_FLAG_PRAGMA_NOCACHE |
        INTERNET_FLAG_RELOAD,
        0);

    if (!hUrl) {
        InternetCloseHandle(hInternet);
        return L"";
    }

    const char* headerNames[] = {
        "icy-name",
        "ice-name",
        "x-audiocast-name"
    };

    std::wstring stationName;
    for (const char* headerName : headerNames) {
        char queryBuffer[512] = {};
        strcpy_s(queryBuffer, headerName);
        DWORD valueSize = sizeof(queryBuffer);
        if (HttpQueryInfoA(hUrl, HTTP_QUERY_CUSTOM, queryBuffer, &valueSize, nullptr)) {
            std::string value = TrimAscii(std::string(queryBuffer));
            if (!value.empty()) {
                stationName = DecodeMetadataToWideString(value);
                break;
            }
        }
    }

    InternetCloseHandle(hUrl);
    InternetCloseHandle(hInternet);
    return stationName;
}

std::wstring ResolveStationNameFromUrl(const std::wstring& url)
{
    if (url.empty()) return L"";
    return TryLoadStationNameFromIcy(wstring_to_utf8(url));
}

bool loadPlaylist(const std::wstring& filename, std::vector<PlaylistItem>& playlist, PlaylistFileText& text)
{
    std::ifstream file(filename, std::ios::binary);
    if (!file.is_open()) return false;
    std::vector<PlaylistItem> loaded;
    PlaylistFileText parsed;
    PlaylistItem entry;
    std::string lead, line;
    bool awaitingUrl = false;
    bool firstLine = true;
    static const std::regex logoAttribute(R"attr((^|[ \t])tvg-logo[ \t]*=[ \t]*"([^"]*)")attr",
        std::regex::icase);

    while (std::getline(file, line)) {
        const bool bom = firstLine && line.compare(0, 3, "\xEF\xBB\xBF") == 0;
        firstLine = false;
        if (bom) line.erase(0, 3);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string value = TrimAscii(line);
        if (!awaitingUrl && loaded.empty() && lead.empty() && value.rfind("#EXTM3U", 0) == 0) {
            parsed.header = (bom ? "\xEF\xBB\xBF" : "") + line;
        }
        else if (value.rfind("#EXTINF:", 0) == 0) {
            if (awaitingUrl) parsed.editable = false;
            entry = {};
            entry.m3uLeading.swap(lead);
            bool quoted = false;
            size_t comma = 8;
            for (; comma < value.size(); ++comma) {
                if (value[comma] == '"') quoted = !quoted;
                else if (value[comma] == ',' && !quoted) break;
            }
            if (comma == value.size()) parsed.editable = false;
            else entry.name = utf8_to_wstring(TrimAscii(value.substr(comma + 1)));
            const auto attributes = value.substr(8, comma - 8);
            std::smatch logo;
            if (std::regex_search(attributes, logo, logoAttribute)) {
                entry.logo = utf8_to_wstring(TrimAscii(logo[2].str()));
            }
            entry.m3uProperties = std::regex_replace(attributes, logoAttribute, "");
            awaitingUrl = true;
        }
        else if (value.empty() || value.front() == '#') {
            if (value.rfind("#EXT-X-", 0) == 0) parsed.editable = false;
            auto& target = awaitingUrl ? entry.m3uBetween : lead;
            target += line;
            target += '\n';
        }
        else if (IsSupportedPlaylistUrl(value)) {
            if (!awaitingUrl) entry.m3uLeading.swap(lead);
            entry.url = utf8_to_wstring(value);
            if (entry.name.empty()) entry.name = entry.url;
            loaded.push_back(std::move(entry));
            entry = {};
            awaitingUrl = false;
        }
        else {
            // Unsupported entries may be read past, but must never be dropped on a save.
            parsed.editable = false;
            entry = {};
            awaitingUrl = false;
        }
    }

    if (awaitingUrl) parsed.editable = false;
    if (file.bad() || (loaded.empty() && !parsed.editable)) return false;
    parsed.trailing = std::move(lead);
    playlist.swap(loaded);
    text = std::move(parsed);
    return true;
}

std::string SerializeStationPlaylist(const std::vector<PlaylistItem>& stations, const PlaylistFileText& text)
{
    const auto singleLine = [](const std::wstring& value) {
        auto result = wstring_to_utf8(value);
        for (char& ch : result) if (ch == '\r' || ch == '\n') ch = ' ';
        return result;
    };
    std::ostringstream file;
    file << text.header << '\n';
    for (const auto& station : stations) {
        file << station.m3uLeading << "#EXTINF:" << (station.m3uProperties.empty() ? "-1" : station.m3uProperties);
        if (!station.logo.empty()) {
            auto logo = singleLine(station.logo);
            std::replace(logo.begin(), logo.end(), '"', ' ');
            file << " tvg-logo=\"" << logo << '"';
        }
        file << ',' << singleLine(station.name) << '\n';
        file << station.m3uBetween << singleLine(station.url) << '\n';
    }
    file << text.trailing;
    return file ? file.str() : std::string{};
}

void SetFluentSurfaceColor(COLORREF color)
{
    g_fluentSurfaceColor.store(color, std::memory_order_relaxed);
    g_coverCompositeDirty.store(true, std::memory_order_relaxed);
}

static bool BlendFluentCorners(SDL_Renderer* renderer, FluentCornerMask& mask,
    int width, int height, int radius, COLORREF background)
{
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    SDL_RenderGetScale(renderer, &scaleX, &scaleY);
    if (scaleX <= 0.0f || scaleY <= 0.0f) return false;

    // Rasterize and place the mask in output pixels, even with a logical SDL viewport.
    const int pixelWidth = static_cast<int>(std::lround(width * scaleX));
    const int pixelHeight = static_cast<int>(std::lround(height * scaleY));
    radius = static_cast<int>(std::lround(radius * (std::min)(scaleX, scaleY)));
    radius = (std::min)({ radius, pixelWidth / 2, pixelHeight / 2 });
    if (radius <= 0) return true;

    const int atlasSide = radius * 2;
    if (!mask.texture || mask.radius != radius) {
        // Rasterize one quadrant and mirror it so the four corners match exactly.
        std::vector<Uint32> quadrant(static_cast<size_t>(radius) * radius, 0);
        {
            const int stride = radius * static_cast<int>(sizeof(Uint32));
            Gdiplus::Bitmap bitmap(radius, radius, stride, PixelFormat32bppARGB,
                reinterpret_cast<BYTE*>(quadrant.data()));
            if (bitmap.GetLastStatus() != Gdiplus::Ok) return false;
            Gdiplus::Graphics graphics(&bitmap);
            graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            const Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255));
            if (graphics.FillEllipse(&white, 0, 0, atlasSide, atlasSide) != Gdiplus::Ok) return false;
        }

        std::vector<Uint32> pixels(static_cast<size_t>(atlasSide) * atlasSide);
        for (int y = 0; y < radius; ++y) {
            const size_t quadrantRow = static_cast<size_t>(y) * radius;
            const size_t top = static_cast<size_t>(y) * atlasSide;
            const size_t bottom = static_cast<size_t>(atlasSide - y - 1) * atlasSide;
            for (int x = 0; x < radius; ++x) {
                const Uint32 coverage = quadrant[quadrantRow + x] >> 24;
                const Uint32 transposedCoverage = quadrant[static_cast<size_t>(x) * radius + y] >> 24;
                const Uint32 alpha = 255u - (coverage + transposedCoverage + 1) / 2;
                const Uint32 pixel = (alpha << 24) | 0x00FFFFFF;
                pixels[top + x] = pixels[top + atlasSide - x - 1] = pixel;
                pixels[bottom + x] = pixels[bottom + atlasSide - x - 1] = pixel;
            }
        }

        SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STATIC, atlasSide, atlasSide);
        if (!texture) return false;
        if (SDL_UpdateTexture(texture, nullptr, pixels.data(), atlasSide * sizeof(Uint32)) != 0 ||
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND) != 0 ||
            SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest) != 0) {
            SDL_DestroyTexture(texture);
            return false;
        }
        if (mask.texture) SDL_DestroyTexture(mask.texture);
        mask = { texture, radius, CLR_INVALID };
    }
    if (mask.color != background) {
        if (SDL_SetTextureColorMod(mask.texture, GetRValue(background), GetGValue(background),
            GetBValue(background)) != 0) return false;
        mask.color = background;
    }

    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 2; ++x) {
            const SDL_Rect source = { x * radius, y * radius, radius, radius };
            const SDL_FRect target = {
                (x ? pixelWidth - radius : 0) / scaleX,
                (y ? pixelHeight - radius : 0) / scaleY,
                radius / scaleX, radius / scaleY
            };
            if (SDL_RenderCopyF(renderer, mask.texture, &source, &target) != 0) return false;
        }
    }
    return true;
}

static SDL_Surface* LoadCoverSurface(const char* coverFile, const std::vector<uint8_t>* embedded)
{
    if (embedded) {
        if (embedded->empty()) return nullptr;
        return IMG_Load_RW(SDL_RWFromConstMem(embedded->data(), static_cast<int>(embedded->size())), 1);
    }
    std::lock_guard<std::mutex> lock(g_coverFileMutex);
    return IMG_Load(coverFile);
}

static bool PrepareCoverTexture(const char* coverFile, CoverArtworkKind kind,
    const std::vector<uint8_t>* embedded, SDL_Texture*& texture, SDL_Rect& contentRect)
{
    if (kind == CoverArtworkKind::LocalPlaceholder) return true;
    auto* surface = LoadCoverSurface(coverFile, embedded);
    if (!surface) return false;
    if (kind == CoverArtworkKind::TrackCover) contentRect = DetectCoverContentRect(surface);
    texture = SDL_CreateTextureFromSurface(gRenderer, surface);
    SDL_FreeSurface(surface);
    return texture != nullptr;
}

static bool HasCoverContent()
{
    return gTexture || g_coverArtworkKind == CoverArtworkKind::LocalPlaceholder;
}

bool initCoverRenderer(HWND hDlg, const char* coverFile, CoverArtworkKind kind,
    const std::vector<uint8_t>* embedded)
{
    if (gRenderer) return reloadCoverTexture(coverFile, kind, embedded);

    HWND hStatic = GetDlgItem(hDlg, IDC_STATIC_IMG);
    if (!hStatic) return false;

    RECT rc;
    GetWindowRect(hStatic, &rc);
    POINT pt1 = { rc.left, rc.top }, pt2 = { rc.right, rc.bottom };
    ScreenToClient(hDlg, &pt1);
    ScreenToClient(hDlg, &pt2);
    rc.left = pt1.x; rc.top = pt1.y;
    rc.right = pt2.x; rc.bottom = pt2.y;

    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return false;

    const int coverSide = (std::min)(w, h);
    if (w != coverSide || h != coverSide) {
        if (!SetWindowPos(hStatic, nullptr, 0, 0, coverSide, coverSide,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)) {
            return false;
        }
        w = coverSide;
        h = coverSide;
        rc.right = rc.left + coverSide;
        rc.bottom = rc.top + coverSide;
    }
    // Создаём SDL окно один раз
    gWindow = SDL_CreateWindow("", rc.left, rc.top, w, h,
        SDL_WINDOW_BORDERLESS | SDL_WINDOW_SHOWN); 
    if (!gWindow) return false;

    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
    SDL_GetWindowWMInfo(gWindow, &wmInfo);
    HWND sdlHwnd = wmInfo.info.win.window;

    SetParent(sdlHwnd, hDlg);
    LONG_PTR style = GetWindowLongPtr(sdlHwnd, GWL_STYLE);
    style &= ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU);
    style |= WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS;
    SetWindowLongPtr(sdlHwnd, GWL_STYLE, style);
    SetWindowPos(sdlHwnd, HWND_TOP, rc.left, rc.top, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "2");
    gRenderer = SDL_CreateRenderer(gWindow, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!gRenderer) {
        gRenderer = SDL_CreateRenderer(gWindow, -1, SDL_RENDERER_SOFTWARE);
        if (!gRenderer) {
            SDL_DestroyWindow(gWindow);
            gWindow = nullptr;
            return false;
        }
    }

    SDL_Texture* initialTexture = nullptr;
    SDL_Rect contentRect{};
    if (!PrepareCoverTexture(coverFile, kind, embedded, initialTexture, contentRect)) {
        SDL_DestroyRenderer(gRenderer);
        SDL_DestroyWindow(gWindow);
        gRenderer = nullptr;
        gWindow = nullptr;
        return false;
    }
    gTexture = initialTexture;
    gCoverContentRect = contentRect;
    g_coverArtworkKind = kind;
    SDL_AddEventWatch(OnCoverRenderReset, nullptr);
    ShowWindow(hStatic, SW_HIDE);

    return true;
}

bool reloadCoverTexture(const char* coverFile, CoverArtworkKind kind,
    const std::vector<uint8_t>* embedded)
{
    if (!gRenderer) {
        //LogToUI("!gRenderer error: " + std::string(SDL_GetError()));
        return false;
    }

    if (kind == CoverArtworkKind::LocalPlaceholder && kind == g_coverArtworkKind) return true;
    SDL_Texture* newTexture = nullptr;
    SDL_Rect newContentRect{};
    if (!PrepareCoverTexture(coverFile, kind, embedded, newTexture, newContentRect)) return false;

    if (g_coverComposite.texture) SDL_DestroyTexture(g_coverComposite.texture);
    g_coverComposite = {};
    if (gTexture) SDL_DestroyTexture(gTexture);
    gTexture = newTexture;
    gCoverContentRect = newContentRect;
    g_coverArtworkKind = kind;

    return true;
}

HWND getCoverRendererWindow()
{
    if (!gWindow || !HasCoverContent()) {
        return nullptr;
    }

    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
    if (!SDL_GetWindowWMInfo(gWindow, &wmInfo)) {
        return nullptr;
    }

    return wmInfo.info.win.window;
}

void ClearCoverArtwork()
{
    const HWND window = getCoverRendererWindow();
    g_coverArtworkKind = CoverArtworkKind::TrackCover;
    if (auto* texture = std::exchange(gTexture, nullptr)) SDL_DestroyTexture(texture);
    if (g_coverComposite.texture) SDL_DestroyTexture(g_coverComposite.texture);
    g_coverComposite = {};
    if (window) ShowWindow(window, SW_HIDE);
}

static SDL_Rect StationLogoDestination(int sourceWidth, int sourceHeight, int width, int height)
{
    constexpr int kMaxLogoSide = 300;
    const double scale = (std::min)({ 1.0,
        static_cast<double>((std::min)(width, kMaxLogoSide)) / sourceWidth,
        static_cast<double>((std::min)(height, kMaxLogoSide)) / sourceHeight });
    const int logoWidth = (std::max)(1, static_cast<int>(std::lround(sourceWidth * scale)));
    const int logoHeight = (std::max)(1, static_cast<int>(std::lround(sourceHeight * scale)));
    return { (width - logoWidth) / 2, (height - logoHeight) / 2, logoWidth, logoHeight };
}

static bool RenderCoverImage(int width, int height, COLORREF background)
{
    if (g_coverArtworkKind == CoverArtworkKind::LocalPlaceholder) {
        return DrawMainCoverPlaceholder(gRenderer, width, height);
    }
    int texW = 0;
    int texH = 0;
    if (SDL_QueryTexture(gTexture, nullptr, nullptr, &texW, &texH) != 0 || texW <= 0 || texH <= 0) {
        return false;
    }

    if (SDL_SetRenderDrawColor(gRenderer, GetRValue(background), GetGValue(background),
        GetBValue(background), 255) != 0 || SDL_RenderClear(gRenderer) != 0) return false;

    if (g_coverArtworkKind == CoverArtworkKind::StationLogo) {
        const SDL_Rect dst = StationLogoDestination(texW, texH, width, height);
        return SDL_RenderCopy(gRenderer, gTexture, nullptr, &dst) == 0;
    }

    SDL_Rect src = gCoverContentRect;
    if (src.x < 0 || src.y < 0 || src.w <= 0 || src.h <= 0 ||
        src.x + src.w > texW || src.y + src.h > texH) {
        src = { 0, 0, texW, texH };
    }
    const int side = (std::min)(src.w, src.h);
    src.x += (src.w - side) / 2;
    src.y += (src.h - side) / 2;
    src.w = src.h = side;

    const SDL_Rect dst = { 0, 0, width, height };
    return SDL_RenderCopy(gRenderer, gTexture, &src, &dst) == 0;
}

static bool PresentCoverFrame(HWND hDlg)
{
    if (!gRenderer || !HasCoverContent()) return false;
    int width = 0, height = 0;
    if (SDL_GetRendererOutputSize(gRenderer, &width, &height) != 0 ||
        width <= 0 || height <= 0 || SDL_RenderSetViewport(gRenderer, nullptr) != 0) return false;

    const COLORREF background = g_fluentSurfaceColor.load(std::memory_order_relaxed);
    const int radius = MulDiv(kFluentMediaCornerRadius, GetDpiForWindow(hDlg), 96);
    if (g_coverCompositeDirty.exchange(false, std::memory_order_relaxed) ||
        g_coverComposite.width != width || g_coverComposite.height != height ||
        g_coverComposite.radius != radius || g_coverComposite.background != background) {
        if (g_coverComposite.texture) SDL_DestroyTexture(g_coverComposite.texture);
        g_coverComposite = {};
    }

    if (!g_coverComposite.texture && SDL_RenderTargetSupported(gRenderer) && !SDL_GetRenderTarget(gRenderer)) {
        // Cache the rounded artwork separately from the track labels.
        auto* target = SDL_CreateTexture(gRenderer, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_TARGET, width, height);
        if (target && SDL_SetTextureBlendMode(target, SDL_BLENDMODE_NONE) == 0 &&
            SDL_SetRenderTarget(gRenderer, target) == 0) {
            const bool prepared = RenderCoverImage(width, height, background) &&
                BlendFluentCorners(gRenderer, g_coverCorners, width, height, radius, background) &&
                DrawMainCoverOutline(gRenderer, width, height, radius);
            if (SDL_SetRenderTarget(gRenderer, nullptr) != 0) {
                SDL_DestroyTexture(target);
                return false;
            }
            if (prepared) g_coverComposite = { std::exchange(target, nullptr), width, height, radius, background };
        }
        if (target) SDL_DestroyTexture(target);
    }
    if (!g_coverComposite.texture ||
        SDL_RenderCopy(gRenderer, g_coverComposite.texture, nullptr, nullptr) != 0) {
        if (!RenderCoverImage(width, height, background)) return false;
        BlendFluentCorners(gRenderer, g_coverCorners, width, height, radius, background);
    }
    DrawMainCoverTrackLabels(gRenderer, width, height);
    SDL_RenderPresent(gRenderer);
    return true;
}

bool redrawCoverImage(HWND hDlg)
{
    // 1. Валидация ресурсов
    if (!gRenderer || !HasCoverContent() || !gWindow) {
        //LogToUI("Error: NULL SDL resource");
        return false;
    }

    HWND hStatic = GetDlgItem(hDlg, IDC_STATIC_IMG);
    if (!hStatic) return false;

    RECT rc;
    GetWindowRect(hStatic, &rc);
    MapWindowPoints(HWND_DESKTOP, hDlg, (LPPOINT)&rc, 2);

    int drawW = rc.right - rc.left;
    int drawH = rc.bottom - rc.top;
    if (drawW <= 0 || drawH <= 0) return false;

    // SetWindowPos может вызывать WM_SIZE до того, как SDL обновит внутренние буферы
    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
    if (SDL_GetWindowWMInfo(gWindow, &wmInfo)) {
        HWND sdlHwnd = wmInfo.info.win.window;
        // Проверяем, нужно ли вообще двигать окно (избегаем лишних пересозданий)
        RECT curRc;
        GetWindowRect(sdlHwnd, &curRc);
        MapWindowPoints(HWND_DESKTOP, hDlg, (LPPOINT)&curRc, 2);

        const bool needsMoveOrResize =
            curRc.left != rc.left || curRc.top != rc.top ||
            curRc.right - curRc.left != drawW || curRc.bottom - curRc.top != drawH;

        int sdlWindowW = 0;
        int sdlWindowH = 0;
        SDL_GetWindowSize(gWindow, &sdlWindowW, &sdlWindowH);
        const bool needsSdlResize = sdlWindowW != drawW || sdlWindowH != drawH;

        if (needsSdlResize) {
            SDL_SetWindowSize(gWindow, drawW, drawH);
        }

        if (needsMoveOrResize) {
            SetWindowPos(sdlHwnd, HWND_TOP, rc.left, rc.top, drawW, drawH,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        else {
            SetWindowPos(sdlHwnd, HWND_TOP, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        if (needsMoveOrResize || needsSdlResize) {
            SDL_PumpEvents();
        }
    }

    return PresentCoverFrame(hDlg);
}


void resetCoverRenderer() {
    auto* renderer = std::exchange(gRenderer, nullptr);
    auto* window = std::exchange(gWindow, nullptr);
    gTexture = nullptr;
    gCoverContentRect = { 0, 0, 0, 0 };
    g_coverArtworkKind = CoverArtworkKind::TrackCover;
    g_coverCorners = {};
    g_coverComposite = {};
    g_coverCompositeDirty.store(false, std::memory_order_relaxed);
    if (renderer) {
        SDL_DelEventWatch(OnCoverRenderReset, nullptr);
        // SDL destroys every remaining texture still attached to this renderer.
        ReleaseMainCoverTrackLabels();
        SDL_DestroyRenderer(renderer);
    }
    if (window) SDL_DestroyWindow(window);
}

void cleanupSDL() {
    resetCoverRenderer();
    IMG_Quit();
    //SDL_Quit();
}

// Initialize WASAPI
HRESULT InitWASAPI(IAudioClient*& audioClient, IAudioRenderClient*& renderClient,
    WAVEFORMATEX*& pwfx, UINT32& bufferFrameCount) {
    HRESULT hr = S_OK;

    // Reset realtime DSP state for the new WASAPI stream.
    ResetRealtimeAudioDspState();
	
    hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        return hr;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
        CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
        (void**)&enumerator);
    if (FAILED(hr)) return hr;

    IMMDevice* device = nullptr;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
    enumerator->Release();
    if (FAILED(hr)) return hr;

    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&audioClient);
    device->Release();
    if (FAILED(hr)) return hr;

    // Get device supported format
    hr = audioClient->GetMixFormat(&pwfx);
    if (FAILED(hr)) {
        audioClient->Release();
        return hr;
    }
        // Try to use device native format
    REFERENCE_TIME hnsBufferDuration = WASAPI_BUFFER_MS * 10000;

    // Try to initialize with obtained format
    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_NOPERSIST,
        hnsBufferDuration,
        0,
        pwfx,
        nullptr);

    // If failed, try to create compatible format
    if (FAILED(hr) && hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
        
        CoTaskMemFree(pwfx);
        audioClient->Release();
        audioClient = nullptr;
        return hr;
    }

    if (FAILED(hr)) {
        CoTaskMemFree(pwfx);
        audioClient->Release();
        audioClient = nullptr;
        return hr;
    }

    // Get buffer size
    hr = audioClient->GetBufferSize(&bufferFrameCount);
    if (FAILED(hr)) {
        CoTaskMemFree(pwfx);
        audioClient->Release();
        audioClient = nullptr;
        return hr;
    }

    // Get interface for writing data
    hr = audioClient->GetService(__uuidof(IAudioRenderClient), (void**)&renderClient);
    if (FAILED(hr)) {
        CoTaskMemFree(pwfx);
        audioClient->Release();
        audioClient = nullptr;
        return hr;
    }

    return hr;
}

static bool IsWaveExtensibleFloat(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

static AVSampleFormat WasapiSampleFormatToAV(const WAVEFORMATEX* wf)
{
    if (!wf) return AV_SAMPLE_FMT_NONE;
    if (IsWaveExtensibleFloat(wf)) return AV_SAMPLE_FMT_FLT;
    if (wf->wBitsPerSample == 32) return AV_SAMPLE_FMT_S32;
    if (wf->wBitsPerSample == 24) return AV_SAMPLE_FMT_S32;
    return AV_SAMPLE_FMT_S16;
}

static bool GetWasapiChannelLayout(const WAVEFORMATEX* wf, AVChannelLayout* layout)
{
    if (!wf || !layout || wf->nChannels == 0) return false;

    *layout = {};
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (wfe->dwChannelMask != 0 &&
            av_channel_layout_from_mask(layout, wfe->dwChannelMask) >= 0 &&
            layout->nb_channels == wf->nChannels) {
            return true;
        }
        av_channel_layout_uninit(layout);
        *layout = {};
    }

    av_channel_layout_default(layout, wf->nChannels);
    return layout->nb_channels == wf->nChannels;
}

bool CanBypassSwResample(AVCodecContext* inputCtx, WAVEFORMATEX* wasapiFormat)
{
    if (!inputCtx || !wasapiFormat) return false;
    if (!IsWaveExtensibleFloat(wasapiFormat)) return false;
    if (inputCtx->sample_fmt != AV_SAMPLE_FMT_FLT) return false;
    if (inputCtx->sample_rate != static_cast<int>(wasapiFormat->nSamplesPerSec)) return false;

    AVChannelLayout in_ch_layout = {};
    if (av_channel_layout_copy(&in_ch_layout, &inputCtx->ch_layout) < 0) {
        return false;
    }
    if (in_ch_layout.order == AV_CHANNEL_ORDER_UNSPEC && in_ch_layout.nb_channels > 0) {
        av_channel_layout_uninit(&in_ch_layout);
        av_channel_layout_default(&in_ch_layout, inputCtx->ch_layout.nb_channels);
    }

    AVChannelLayout out_ch_layout = {};
    bool hasOutputLayout = GetWasapiChannelLayout(wasapiFormat, &out_ch_layout);
    bool canBypass = hasOutputLayout &&
        av_channel_layout_compare(&in_ch_layout, &out_ch_layout) == 0;

    av_channel_layout_uninit(&in_ch_layout);
    av_channel_layout_uninit(&out_ch_layout);
    return canBypass;
}

// Function to initialize swresample
SwrContext* InitSwResample(AVCodecContext* inputCtx, WAVEFORMATEX* wasapiFormat) {
    SwrContext* swr = nullptr;

    // Define input parameters
    AVChannelLayout in_ch_layout = {};
    if (av_channel_layout_copy(&in_ch_layout, &inputCtx->ch_layout) < 0) {
        return nullptr;
    }
    if (in_ch_layout.order == AV_CHANNEL_ORDER_UNSPEC && in_ch_layout.nb_channels > 0) {
        av_channel_layout_uninit(&in_ch_layout);
        av_channel_layout_default(&in_ch_layout, inputCtx->ch_layout.nb_channels);
    }

    // Output sample format: choose by WASAPI format + bits-per-sample
    AVSampleFormat output_fmt = WasapiSampleFormatToAV(wasapiFormat);

    AVChannelLayout out_ch_layout = {};
    if (!GetWasapiChannelLayout(wasapiFormat, &out_ch_layout)) {
        av_channel_layout_uninit(&in_ch_layout);
        return nullptr;
    }

    if (CanBypassSwResample(inputCtx, wasapiFormat)) {
        av_channel_layout_uninit(&in_ch_layout);
        av_channel_layout_uninit(&out_ch_layout);
        return nullptr;
    }

    // Create swresample context
    int ret = swr_alloc_set_opts2(&swr,
        &out_ch_layout,
        output_fmt,
        wasapiFormat->nSamplesPerSec,
        &in_ch_layout,
        inputCtx->sample_fmt,
        inputCtx->sample_rate,
        0,
        nullptr);

    if (ret < 0 || !swr) {
        av_channel_layout_uninit(&in_ch_layout);
        av_channel_layout_uninit(&out_ch_layout);
        return nullptr;
    }

    // Повышаем качество ресемплинга, если сборка FFmpeg поддерживает soxr.
    if (av_opt_set(swr, "resampler", "soxr", 0) >= 0) {
        av_opt_set_int(swr, "precision", 28, 0);
        av_opt_set_int(swr, "cheby", 0, 0);
    }

    // Initialize
    ret = swr_init(swr);
    if (ret < 0) {
        swr_free(&swr);
        av_channel_layout_uninit(&in_ch_layout);
        av_channel_layout_uninit(&out_ch_layout);
        return nullptr;
    }

    av_channel_layout_uninit(&in_ch_layout);
    av_channel_layout_uninit(&out_ch_layout);
    return swr;
}

static bool GetFrameChannelLayout(const AVFrame* frame, AVChannelLayout* layout)
{
    if (!frame || !layout) return false;

    if (av_channel_layout_copy(layout, &frame->ch_layout) >= 0 &&
        layout->nb_channels > 0) {
        if (layout->order == AV_CHANNEL_ORDER_UNSPEC) {
            int channels = layout->nb_channels;
            av_channel_layout_uninit(layout);
            av_channel_layout_default(layout, channels);
        }
        return layout->nb_channels > 0;
    }

    *layout = {};
    av_channel_layout_default(layout, frame->ch_layout.nb_channels);
    return layout->nb_channels > 0;
}

static bool GetCodecContextChannelLayout(const AVCodecContext* ctx, AVChannelLayout* layout)
{
    if (!ctx || !layout) return false;

    if (av_channel_layout_copy(layout, &ctx->ch_layout) >= 0 &&
        layout->nb_channels > 0) {
        if (layout->order == AV_CHANNEL_ORDER_UNSPEC) {
            int channels = layout->nb_channels;
            av_channel_layout_uninit(layout);
            av_channel_layout_default(layout, channels);
        }
        return layout->nb_channels > 0;
    }

    *layout = {};
    return false;
}

static bool CanBypassSwResampleFrame(const AVFrame* frame, WAVEFORMATEX* wasapiFormat)
{
    if (!frame || !wasapiFormat) return false;
    if (!IsWaveExtensibleFloat(wasapiFormat)) return false;
    if (frame->format != AV_SAMPLE_FMT_FLT) return false;
    if (frame->sample_rate != static_cast<int>(wasapiFormat->nSamplesPerSec)) return false;

    AVChannelLayout in_ch_layout = {};
    if (!GetFrameChannelLayout(frame, &in_ch_layout)) {
        return false;
    }

    AVChannelLayout out_ch_layout = {};
    bool hasOutputLayout = GetWasapiChannelLayout(wasapiFormat, &out_ch_layout);
    bool canBypass = hasOutputLayout &&
        av_channel_layout_compare(&in_ch_layout, &out_ch_layout) == 0;

    av_channel_layout_uninit(&in_ch_layout);
    av_channel_layout_uninit(&out_ch_layout);
    return canBypass;
}

static SwrContext* InitSwResampleForFrame(const AVFrame* frame, WAVEFORMATEX* wasapiFormat)
{
    if (!frame || !wasapiFormat) return nullptr;
    if (CanBypassSwResampleFrame(frame, wasapiFormat)) return nullptr;

    AVChannelLayout in_ch_layout = {};
    if (!GetFrameChannelLayout(frame, &in_ch_layout)) {
        return nullptr;
    }

    AVChannelLayout out_ch_layout = {};
    if (!GetWasapiChannelLayout(wasapiFormat, &out_ch_layout)) {
        av_channel_layout_uninit(&in_ch_layout);
        return nullptr;
    }

    SwrContext* newSwr = nullptr;
    int ret = swr_alloc_set_opts2(&newSwr,
        &out_ch_layout,
        WasapiSampleFormatToAV(wasapiFormat),
        wasapiFormat->nSamplesPerSec,
        &in_ch_layout,
        static_cast<AVSampleFormat>(frame->format),
        frame->sample_rate,
        0,
        nullptr);

    if (ret >= 0 && newSwr) {
        if (av_opt_set(newSwr, "resampler", "soxr", 0) >= 0) {
            av_opt_set_int(newSwr, "precision", 28, 0);
            av_opt_set_int(newSwr, "cheby", 0, 0);
        }
        ret = swr_init(newSwr);
    }

    av_channel_layout_uninit(&in_ch_layout);
    av_channel_layout_uninit(&out_ch_layout);

    if (ret < 0) {
        swr_free(&newSwr);
        return nullptr;
    }

    return newSwr;
}

int init_audio_filter_graph(
    AVFilterGraph* graph,
    enum AVSampleFormat sample_fmt,
    int sample_rate,
    uint64_t channel_layout,
    float volume_start,
    AVFilterContext** out_abuf,
    AVFilterContext** out_aeq,
    AVFilterContext** out_avol,
    AVFilterContext** out_asink)
{
    int ret = 0;
    AVFilterContext* abuf = nullptr;
    AVFilterContext* preHeadroom = nullptr;
    AVFilterContext* eqFilters[kParametricEqBandCount] = {};
    AVFilterContext* bass = nullptr;
    AVFilterContext* treble = nullptr;
    AVFilterContext* lnorm = nullptr;
    AVFilterContext* makeupGain = nullptr;
    AVFilterContext* avol = nullptr;
    AVFilterContext* asink = nullptr;
    
    char args[512];
    char eq_args[256];
    char vol_args[256];
    char layout_desc[128] = {};

    // Get filters
    const AVFilter* f_abuffer = avfilter_get_by_name("abuffer");
    const AVFilter* f_equalizer = avfilter_get_by_name("equalizer");
    const AVFilter* f_bass = avfilter_get_by_name("bass");
    const AVFilter* f_treble = avfilter_get_by_name("treble");
    const AVFilter* f_lnorm = avfilter_get_by_name("loudnorm");
    const AVFilter* f_volume = avfilter_get_by_name("volume");
    const AVFilter* f_buffersink = avfilter_get_by_name("abuffersink");

    if (!f_abuffer || !f_equalizer || !f_bass || !f_treble || !f_volume || !f_buffersink) {
      
        return AVERROR_FILTER_NOT_FOUND;
    }

    current_volume.store(volume_start);
    current_eq_gain_bass.store(g_parametricEqGainDb[0].load());
    current_eq_gain.store(g_parametricEqGainDb[kParametricEqBandCount - 1].load());

    AVChannelLayout input_layout = {};
    if (av_channel_layout_from_mask(&input_layout, channel_layout) >= 0) {
        if (av_channel_layout_describe(&input_layout, layout_desc, sizeof(layout_desc)) < 0) {
            layout_desc[0] = '\0';
        }
        av_channel_layout_uninit(&input_layout);
    }

    if (layout_desc[0] == '\0') {
        strcpy_s(layout_desc, channel_layout == AV_CH_LAYOUT_MONO ? "mono" : "stereo");
    }

    // Create abuffer argument string
    snprintf(args, sizeof(args),
        "sample_rate=%d:sample_fmt=%s:channel_layout=%s",
        sample_rate,
        av_get_sample_fmt_name(sample_fmt),
        layout_desc);

    // Create input abuffer filter
    ret = avfilter_graph_create_filter(&abuf, f_abuffer, "in", args, nullptr, graph);
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }

    // -3 dB запас перед EQ/effects.
    ret = avfilter_graph_create_filter(&preHeadroom, f_volume, "preHeadroom", "volume=0.70794576", nullptr, graph);
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }

    for (int band = 0; band < kParametricEqBandCount; ++band) {
        char filterName[16] = {};
        snprintf(filterName, sizeof(filterName), "peq%d", band);
        snprintf(eq_args, sizeof(eq_args), "f=%.1f:width_type=q:w=%.3f:g=%.2f",
            g_parametricEqFrequenciesHz[band],
            g_parametricEqQ[band].load(),
            g_parametricEqGainDb[band].load());

        ret = avfilter_graph_create_filter(&eqFilters[band], f_equalizer, filterName, eq_args, nullptr, graph);
        if (ret < 0) {
            OutputDebugStringA(av_error_string(ret).c_str());
            return ret;
        }

        FillMemory(eq_args, sizeof(eq_args), 0);
    }
	// Create bass filter
    ret = avfilter_graph_create_filter(&bass, f_bass, "bassFx", "g=1.0", nullptr, graph);
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
	// Create treble filter
    ret = avfilter_graph_create_filter(&treble, f_treble, "trebleFx", "g=2.0", nullptr, graph);
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
    // Restore the -3 dB pre-FX headroom before the user-controlled volume.
    ret = avfilter_graph_create_filter(&makeupGain, f_volume, "makeupGain", "volume=0.70794576", nullptr, graph); //запас почти -1.5 dB
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
    // Create volume argument string
    snprintf(vol_args, sizeof(vol_args), "volume=%.2f", volume_start);
    // Create volume filter
    ret = avfilter_graph_create_filter(&avol, f_volume, "postVol", vol_args, nullptr, graph);
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
    // Create output abuffersink filter
    ret = avfilter_graph_create_filter(&asink, f_buffersink, "out", nullptr, nullptr, graph);
    if (ret < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
    // Link filters in chain: in -> preHeadroom -> peq0..peq4 -> bass -> treble -> makeup -> vol -> out
	//+preHeadroom
    if ((ret = avfilter_link(abuf, 0, preHeadroom, 0)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
    AVFilterContext* previous = preHeadroom;
    for (int band = 0; band < kParametricEqBandCount; ++band) {
        if ((ret = avfilter_link(previous, 0, eqFilters[band], 0)) < 0) {
            OutputDebugStringA(av_error_string(ret).c_str());
            return ret;
        }
        previous = eqFilters[band];
    }
	//+bass 
    if ((ret = avfilter_link(previous, 0, bass, 0)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
	//+treble
    if ((ret = avfilter_link(bass, 0, treble, 0)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
	//+makeup
    if ((ret = avfilter_link(treble, 0, makeupGain, 0)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
	//+volume   
    if ((ret = avfilter_link(makeupGain, 0, avol, 0)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }
	//+out
    if ((ret = avfilter_link(avol, 0, asink, 0)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }

    // Configure graph
    if ((ret = avfilter_graph_config(graph, nullptr)) < 0) {
        OutputDebugStringA(av_error_string(ret).c_str());
        return ret;
    }

    // Return created filter contexts
    if (out_abuf) *out_abuf = abuf;
    if (out_aeq) *out_aeq = eqFilters[0];
    if (out_avol) *out_avol = avol;
    if (out_asink) *out_asink = asink;

 
    return 0;
}

// Helper: AVRational -> "num/den"
static std::string rational_to_string(const AVRational& r) {
    if (r.num == 0 && r.den == 0) return {};
    std::ostringstream ss;
    ss << r.num << "/" << r.den;
    return ss.str();
}

std::string oldssout = "";
static int g_displayedCodecparKbit = 0;

void print_and_check_all_metadata(AVFormatContext* fmt, std::string& out) {
    
    if (!fmt) return;
    
    out.clear();
    const bool streamInfoAllowed = g_audioStreamInfoAllowed.load();

    AVDictionaryEntry* tag = nullptr;
    // Format-level metadata
    while ((tag = av_dict_get(fmt->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
        if (tag->key && tag->value) {
            if (!out.empty()) out += '\n';
            out += tag->key;
            out += " = ";
            out += tag->value;
        }
    }

    // Stream-level metadata
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if (!st) continue;
        AVDictionaryEntry* st_tag = nullptr;
        while ((st_tag = av_dict_get(st->metadata, "", st_tag, AV_DICT_IGNORE_SUFFIX))) {
            if (st_tag->key && st_tag->value) {
                if (!out.empty()) out += '\n';
                out += "stream";
                out += std::to_string(i);
                out += '.';
                out += st_tag->key;
                out += " = ";
                out += st_tag->value;
            }
        }

        std::ostringstream ssout;
        // AVStream basic fields
        if (st->index >= 0) ssout << "index = " << st->index << '\n';
        if (st->id != 0) ssout << "id = " << st->id << '\n';
        if (auto tb = rational_to_string(st->time_base); !tb.empty()) ssout << "time_base = " << tb << '\n';
        if (st->start_time != AV_NOPTS_VALUE) ssout << "start_time = " << st->start_time << '\n';
        if (st->duration != AV_NOPTS_VALUE) ssout << "duration = " << st->duration << '\n';
        if (st->nb_frames > 0) ssout << "nb_frames = " << st->nb_frames << '\n';
        if (auto rf = rational_to_string(st->r_frame_rate); !rf.empty()) ssout << "r_frame_rate = " << rf << '\n';
        if (auto af = rational_to_string(st->avg_frame_rate); !af.empty()) ssout << "avg_frame_rate = " << af << '\n';
        if (st->disposition) ssout << "disposition = " << st->disposition << '\n';

        if (!out.empty()) out += '\n';
        out += ssout.str();

        // also include codecpar basic info if present
        if (st->codecpar) {
            std::ostringstream ssout;
            if (!out.empty()) out += '\n';
            std::string codec_name;
            if (st->codecpar->codec_id) {
                codec_name = avcodec_get_name(st->codecpar->codec_id);
                out += "Codec name: ";
                out += codec_name;
                out += '\n';
            }
            if (st->codecpar->format != 0) ssout << "format = " << st->codecpar->format << '\n';
            if (st->codecpar->bit_rate > 0) ssout << "bit_rate = " << st->codecpar->bit_rate << '\n';
            if (st->codecpar->bits_per_coded_sample > 0) ssout << "bits_per_coded_sample = " << st->codecpar->bits_per_coded_sample << '\n';
            if (st->codecpar->sample_rate > 0) ssout << "sample_rate = " << st->codecpar->sample_rate << '\n';
     
            out += ssout.str();

			//LogToUI(out);

            if (streamInfoAllowed && oldssout == out) continue;
            // Формируем однострочный текст для заголовка
            std::ostringstream header_ss;

            auto append_dot = [&header_ss]() {
                if (!header_ss.str().empty()) {
                    header_ss << " \xE2\x80\xA2 ";
                }
                };

            if (!codec_name.empty()) {
                std::transform(codec_name.begin(), codec_name.end(), codec_name.begin(),
                    [](unsigned char c) { return std::toupper(c); });
                header_ss << codec_name;
            }
            int pendingCodecparKbit = 0;
            if (st->codecpar->bit_rate > 0) {
                pendingCodecparKbit = static_cast<int>((st->codecpar->bit_rate) / 1000); // округление к ближайшему
                const int displayedKbit = (g_displayedCodecparKbit > 0) ? g_displayedCodecparKbit : pendingCodecparKbit;
                append_dot();
                header_ss << displayedKbit << "kbps";
            }
            if (st->codecpar->sample_rate > 0) {
                float srate = st->codecpar->sample_rate / 1000.0f;
                std::ostringstream ss;
                ss << std::fixed << std::setprecision(1) << srate;
                append_dot();
                header_ss << ss.str() << "kHz";
            }
            std::string header_str = header_ss.str();

            if (!header_str.empty() && streamInfoAllowed) {
                if (pendingCodecparKbit > 0 && g_displayedCodecparKbit <= 0) {
                    g_displayedCodecparKbit = pendingCodecparKbit;
                }
                PostUiWideMessage(WM_APP_STREAM_INFO, utf8_to_wstring(header_str));
                oldssout = out;
            }
        }
    }
	
}

// Function to decode ICY metadata
std::string decode_icy_metadata(const std::string& metadata) {

    // Remove leading and trailing whitespace
    std::string trimmed = metadata;
    while (!trimmed.empty() && std::isspace(trimmed[0])) trimmed.erase(0, 1);
    while (!trimmed.empty() && std::isspace(trimmed.back())) trimmed.pop_back();

    std::string	result = trimmed;

    // Replace HTML entities
    std::vector<std::pair<std::string, std::string>> replacements = {
        {"&amp;", "&"},
        {"&quot;", "\""},
        {"&apos;", "'"},
        {"&lt;", "<"},
        {"&gt;", ">"},
        {"&#39;", "'"},
        {"&#34;", "\""},
        {"&nbsp;", " "}
    };

    for (const auto& repl : replacements) {
        size_t pos = 0;
        while ((pos = result.find(repl.first, pos)) != std::string::npos) {
            result.replace(pos, repl.first.length(), repl.second);
            pos += repl.second.length();
        }
    }

    // Remove extra spaces
    result.erase(std::unique(result.begin(), result.end(),
        [](char a, char b) { return a == ' ' && b == ' '; }), result.end());
    
    return result;
}


void StartMetadataTimer() {
    if (!g_hMainWnd) return;
    KillTimer(g_hMainWnd, ID_TIMER_METADATA);
    SetTimer(g_hMainWnd, ID_TIMER_METADATA, METADATA_UPDATE_INTERVAL_MS, NULL);
}


void StopMetadataTimer() {
    if (!g_hMainWnd) return;
    KillTimer(g_hMainWnd, ID_TIMER_METADATA);
}

std::string oldmeta = "";
void ResetMetadataCaches(bool resetDisplayedBitrate) { //очистка глобальных переменных, чтобы при смене трека не было артефактов от старых данных
    oldssout.clear();
    oldmeta.clear();
    if (resetDisplayedBitrate) {
        g_displayedCodecparKbit = 0;
    }
}

// Удалить все вхождения
void remove_all_patterns(std::string& s, const std::string& pat) {
    size_t pos = 0;
    while ((pos = s.find(pat, pos)) != std::string::npos) {
        s.erase(pos, pat.length());
    }
}

// список паттернов и флаг
void remove_patterns(std::string& s, const std::vector<std::string>& patterns, bool remove_all = true) {
    for (const auto& pat : patterns) {
        if (pat.empty()) continue;
        if (remove_all) remove_all_patterns(s, pat);
    }
}

//Pulsedriver - Superstar (Radio Mix) |1|

static void NormalizePlusEncodedTrackMetadata(std::string& value)
{
    const size_t separator = value.find("+-+");
    if (separator == std::string::npos) return;

    std::replace(value.begin(), value.end(), '+', ' ');
    std::string artist = TrimAscii(value.substr(0, separator));
    const std::string title = TrimAscii(value.substr(separator + 3));
    const size_t half = artist.size() / 2;
    if (half > 0 && artist.size() == 2 * half && artist.compare(0, half, artist, half, half) == 0) {
        artist.resize(half);
    }

    if (artist.empty()) value = title;
    else if (title.empty()) value = std::move(artist);
    else value = artist + " - " + title;
}

static std::string CollapseRepeatedTrailingTitle(std::string value)
{
    value = TrimAscii(value);

    const std::string artistSep = " - ";
    const size_t sepPos = value.find(artistSep);
    if (sepPos == std::string::npos) {
        return value;
    }

    std::string artist = TrimAscii(value.substr(0, sepPos));
    std::string title = TrimAscii(value.substr(sepPos + artistSep.size()));

    // 1. Схлопываем повтор артиста: "666, 666" -> "666"
    {
        std::vector<std::string> parts;
        size_t pos = 0;

        while (true) {
            const size_t p = artist.find(", ", pos);
            if (p == std::string::npos) {
                parts.push_back(TrimAscii(artist.substr(pos)));
                break;
            }

            parts.push_back(TrimAscii(artist.substr(pos, p - pos)));
            pos = p + 2;
        }

        std::vector<std::string> kept;
        for (const auto& part : parts) {
            if (part.empty()) {
                continue;
            }

            if (kept.empty() || kept.back() != part) {
                kept.push_back(part);
            }
        }

        artist.clear();
        for (size_t i = 0; i < kept.size(); ++i) {
            if (i != 0) {
                artist += ", ";
            }
            artist += kept[i];
        }
    }

    // 2. Нормализуем заголовок для сравнения:
    // "The Real Bass (Radio Mix)" -> "The Real Bass"
    auto titleCore = [](std::string s) {
        s = TrimAscii(s);

        while (!s.empty() && s.back() == ')') {
            const size_t openPos = s.rfind('(');
            if (openPos == std::string::npos) {
                break;
            }
            s = TrimAscii(s.substr(0, openPos));
        }

        return s;
        };

    const std::vector<std::string> titleSeps = { " / ", " : ", " - " };

    std::vector<std::string> parts;
    std::vector<std::string> seps;

    size_t pos = 0;
    while (true) {
        size_t bestPos = std::string::npos;
        std::string bestSep;

        for (const auto& sep : titleSeps) {
            const size_t p = title.find(sep, pos);
            if (p != std::string::npos &&
                (bestPos == std::string::npos || p < bestPos)) {
                bestPos = p;
                bestSep = sep;
            }
        }

        if (bestPos == std::string::npos) {
            parts.push_back(TrimAscii(title.substr(pos)));
            break;
        }

        parts.push_back(TrimAscii(title.substr(pos, bestPos - pos)));
        seps.push_back(bestSep);
        pos = bestPos + bestSep.size();
    }

    if (parts.empty()) {
        return artist;
    }

    const std::string firstCore = titleCore(parts.front());

    // Убираем повторяющиеся хвостовые варианты заголовка:
    // "Title (Radio Mix) / Title : Title (Radio Mix)" -> "Title (Radio Mix)"
    while (parts.size() > 1 && titleCore(parts.back()) == firstCore) {
        parts.pop_back();
        seps.pop_back();
    }

    std::string normalizedTitle = parts.front();
    for (size_t i = 0; i < seps.size(); ++i) {
        normalizedTitle += seps[i];
        normalizedTitle += parts[i + 1];
    }

    if (artist.empty()) {
        return normalizedTitle;
    }

    if (normalizedTitle.empty()) {
        return artist;
    }

    return artist + artistSep + normalizedTitle;
}

void replace_all(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.length(), to);
        pos += to.length(); // шаг вперёд, чтобы не зациклиться если to содержит from
    }
}

std::string remove_prefix(std::string s) {
    // "123 | Текст"
    {
        size_t i = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i < s.size() && s[i] == '|') {
            ++i;
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            return s.substr(i);
        }
    }

    // "Текст |123" | "Текст | 123" | "Текст |123|" | "ntrc + |1|"
    {
        size_t end = s.size();

        // необязательный закрывающий '|' (для шаблона "|N|")
        if (end > 0 && s[end - 1] == '|') {
            --end;
        }

        // пробелы перед цифрами
        while (end > 0 && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;

        // сами цифры (сканируем назад)
        size_t digits_end = end;
        while (end > 0 && std::isdigit(static_cast<unsigned char>(s[end - 1]))) --end;

        if (digits_end > end) {                     // цифры действительно были
            // пробелы между цифрами и '|'
            while (end > 0 && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;

            // открывающий '|'
            if (end > 0 && s[end - 1] == '|') {
                size_t cut = end - 1;               // позиция '|'
                // пробелы перед '|'
                while (cut > 0 && std::isspace(static_cast<unsigned char>(s[cut - 1]))) --cut;
                return s.substr(0, cut);
            }
        }
    }

    return s; // шаблон не найден — вернуть как есть
}

static std::string ToLowerAsciiCopy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

static std::wstring TrimWideMetadata(std::wstring value)
{
    value.erase(value.begin(),
        std::find_if(value.begin(), value.end(), [](wchar_t ch) { return !std::iswspace(ch); }));
    value.erase(
        std::find_if(value.rbegin(), value.rend(), [](wchar_t ch) { return !std::iswspace(ch); }).base(),
        value.end());
    return value;
}

static std::wstring SanitizeIcyStationName(const std::string& value)
{
    std::wstring stationName = DecodeMetadataToWideString(TrimAscii(value));
    for (wchar_t& ch : stationName) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            ch = L' ';
        }
    }

    stationName = TrimWideMetadata(stationName);
    if (stationName.size() > 128) {
        stationName.resize(128);
        stationName = TrimWideMetadata(stationName);
    }

    return stationName;
}

static void PostIcyStationNameFromMetadata(const std::map<std::string, std::string>& metaMap)
{
    if (!g_enableIcyStationNameUpdates) {
        return;
    }

    static const char* stationNameKeys[] = {
        "icy-name",
        "ice-name",
        "x-audiocast-name"
    };

    std::wstring stationName;
    for (const auto& pair : metaMap) {
        const std::string lowerKey = ToLowerAsciiCopy(pair.first);
        for (const char* stationNameKey : stationNameKeys) {
            if (lowerKey == stationNameKey) {
                stationName = SanitizeIcyStationName(pair.second);
                break;
            }
        }
        if (!stationName.empty()) {
            break;
        }
    }

    if (stationName.empty() || !g_hMainWnd) {
        return;
    }

    auto* payload = new StationNameFromIcyPayload();
    payload->generation = g_playbackGeneration.load();
    payload->name = std::move(stationName);

    if (!PostMessageW(g_hMainWnd, WM_APP_STATION_NAME_FROM_ICY, 0, reinterpret_cast<LPARAM>(payload))) {
        delete payload;
    }
}

// Function to get metadata from format context
void update_stream_metadata() {

    AVFormatContext* const context = formatCtx;
    if (!context) return;
    const unsigned long generation = g_playbackGeneration.load();
    const std::wstring stationUrl = context->url ? utf8_to_wstring(context->url) : L"";

    std::string meta;
    print_and_check_all_metadata(context, meta);
    
    if (meta.empty()) return;
    if (oldmeta == meta) return;
    oldmeta = meta;
	//всё, что не нужно, удаляем
    std::vector<std::string> patterns = { "Now Playing: ",
                                          " *** www.ipmusic.ch",
                                          "AutoDJ: ",
                                          "-year",
										  "Now Playing\\: "
                                        };

    remove_patterns(meta, patterns, true); // true — удалить все вхождения
    static const std::regex whitespaceBeforeComma(R"([ \t]+,)");
    meta = std::regex_replace(meta, whitespaceBeforeComma, ",");
    // заменяем "[," на "["
	replace_all(meta, "[,", "[");

    meta = decode_icy_metadata(meta);
    std::string new_metadata;
    std::string parsedArtist;
    std::string parsedTitle;

    //LogToUI(meta);
    
    // Parse meta string which contains all metadata in "key = value" format on each line
    std::istringstream stream(meta);
    std::string line;
    std::map<std::string, std::string> meta_map;

    while (std::getline(stream, line)) {
        size_t eq_pos = line.find(" = ");
        if (eq_pos != std::string::npos) {
            std::string key = line.substr(0, eq_pos);
            std::string value = line.substr(eq_pos + 3); // length of " = "
            if (!value.empty() && value.back() == ',') {
                value.pop_back();
            }
            for (size_t i = 0; i + 1 < value.size(); ++i) {
                if (value[i] == ',' && value[i + 1] != ' ') {
                    value.insert(i + 1, " ");
                    ++i; // сдвигаемся после вставки
                }
            }
            meta_map[key] = value;
        }
    }

	//ищет название станции в метаданных и отправляет его в UI
    //PostIcyStationNameFromMetadata(meta_map);

    // Function to find value by key (exact match)
    auto find_value = [&meta_map](const std::string& key) -> std::string {
        auto it = meta_map.find(key);
        if (it != meta_map.end() && !it->second.empty()) {
            return it->second;
        }
        return "";
        };

    // find StreamTitle
    new_metadata = TrimAscii(find_value("StreamTitle"));
    if (new_metadata.find_first_not_of(" -") == std::string::npos) new_metadata.clear();
    const bool combinedStreamTitle = !new_metadata.empty();

    // If not found, try ARTIST and TITLE
    if (new_metadata.empty()) {
        auto& artist = parsedArtist;
        auto& title = parsedTitle;
        artist = find_value("ARTIST");
        title = find_value("TITLE");
        if (artist.empty() || title.empty()) {
            for (const auto& pair : meta_map) {
                const std::string& key = pair.first;
                if (key.find("ARTIST") != std::string::npos && artist.empty()) {
                    artist = pair.second;
                }
                if (key.find("TITLE") != std::string::npos && title.empty()) {
                    title = pair.second;
                }
            }
        }
        if (!artist.empty() && !title.empty()) {
            new_metadata = artist + " - " + title;
        }
        else if (!artist.empty()) {
            new_metadata = artist;
        }
        else if (!title.empty()) {
            new_metadata = title;
        }

    }

    if (new_metadata.empty()) {

        std::string key = "title = ";
        auto pos = meta.find(key);
        if (pos != std::string::npos) {
            pos += key.size();
            auto end = meta.find('\n', pos);
            parsedTitle = meta.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            new_metadata = parsedTitle;
        }

		key = "artist = ";
        pos = meta.find(key);
        if (pos != std::string::npos) {
            pos += key.size();
            auto end = meta.find('\n', pos);
            parsedArtist = meta.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            if (!parsedArtist.empty()) {
                if (!new_metadata.empty()) {
                    new_metadata = parsedArtist + " - " + new_metadata;
                }
                else {
                    new_metadata = parsedArtist;
                }
            }
		}
    }

    if (!new_metadata.empty()) {
        if (parsedArtist.empty()) NormalizePlusEncodedTrackMetadata(new_metadata);
        //1.
        while (!new_metadata.empty() && (new_metadata.front() == '-' || new_metadata.front() == ' ')) {
            new_metadata.erase(new_metadata.begin());
        }

        if (new_metadata.empty()) return;

        //2.
        new_metadata = remove_prefix(new_metadata);//потом добавить удаление других шаблонов, если будут замечены

        new_metadata = std::regex_replace(new_metadata, std::regex("—"), "-");
        if (combinedStreamTitle &&
            (stationUrl == L"https://stream.radioclub80.cl:8042/baladas80.ogg" ||
             stationUrl == L"http://stream.radioclub80.cl:8042/baladas80.ogg") &&
            new_metadata.find(" - ") == std::string::npos) {
            static const std::regex artistTitleYear(R"(^([^,\s][^,]*),[ \t]*([^,\s].*,[ \t]*[0-9]{4})[ \t]*$)");
            std::smatch parts;
            if (std::regex_match(new_metadata, parts, artistTitleYear)) {
                new_metadata = parts[1].str() + " - " + parts[2].str();
            }
        }
		new_metadata = CollapseRepeatedTrailingTitle(new_metadata);// удаляем повторяющуюся часть ("Artist - Title - Title" -> "Artist - Title")
        std::wstring decoded_metadata = DecodeMetadataToWideString(new_metadata);
        if (decoded_metadata.empty()) return;
        std::string normalized_metadata = wstring_to_utf8(decoded_metadata);
       
        const bool appendHistory = current_metadata != normalized_metadata;
        if (appendHistory) current_metadata = normalized_metadata;

        StationTrack track;
        track.artist = DecodeMetadataToWideString(parsedArtist);
        if (track.artist.empty()) {
            const size_t separator = decoded_metadata.find(L" - ");
            if (separator != std::wstring::npos && separator > 0 && separator + 3 < decoded_metadata.size()) {
                track.artist = decoded_metadata.substr(0, separator);
                track.title = decoded_metadata.substr(separator + 3);
            }
            else track.title = decoded_metadata;
        }
        else {
            track.title = DecodeMetadataToWideString(parsedTitle);
        }
        if (g_hMainWnd) {
            auto* payload = new TrackMetadataPayload{ std::move(decoded_metadata), stationUrl, std::move(track), appendHistory };
            if (!PostMessageW(g_hMainWnd, WM_APP_METADATA_UPDATED, generation, reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
        }
    }
}

bool ReinitializeWASAPI(IAudioClient*& audioClient, IAudioRenderClient*& renderClient,
    WAVEFORMATEX*& pwfx, UINT32& bufferFrameCount) {

    // Освобождаем текущие ресурсы
    if (pwfx)
    {
        CoTaskMemFree(pwfx);
		pwfx = nullptr;
    }


    if (renderClient) {
        renderClient->Release();
        renderClient = nullptr;
    }
    if (audioClient) {
        audioClient->Stop();
        audioClient->Reset();
        audioClient->Release();
        audioClient = nullptr;
    }

    // Инициализируем заново
    // Reset realtime DSP state so stale filter state from the old stream
    // does not produce a transient click at the start of the new one.
    ResetRealtimeAudioDspState();
      
    HRESULT hr = InitWASAPI(audioClient, renderClient, pwfx, bufferFrameCount);
    if (FAILED(hr)) {
        //LogToUI("Failed to reinitialize WASAPI: 0x" + std::to_string(hr));
        return false;
    }

    hr = audioClient->Start();
    if (FAILED(hr)) {
        //LogToUI("Failed to start WASAPI after reinitialization: 0x" + std::to_string(hr));
        return false;
    }

    return true;
}


struct MmcssAudioThreadRegistration {
    HANDLE task = nullptr;

    MmcssAudioThreadRegistration()
    {
        DWORD taskIndex = 0;
        task = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
        if (task) {
            AvSetMmThreadPriority(task, AVRT_PRIORITY_HIGH);
        }
    }

    ~MmcssAudioThreadRegistration()
    {
        if (task) {
            AvRevertMmThreadCharacteristics(task);
        }
    }
};

void PlaybackLoop(AVFormatContext*& formatCtx,
    AVCodecContext*& codecCtx,
    int& audioStreamIndex,
    IAudioClient* audioClient,
    IAudioRenderClient* renderClient,
    UINT32 bufferFrameCount,
    WAVEFORMATEX* pwfx,
    SwrContext*& swr,
    const char* radioUrl,
    unsigned long playbackGeneration) {

    MmcssAudioThreadRegistration mmcssAudio;

    ResetRealtimeAudioDspState();
    ResetLimiterGainRider();

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    if (!packet || !frame) {
        LogToUI("FFmpeg PlaybackLoop: failed to allocate AVPacket/AVFrame");
        av_packet_free(&packet);
        av_frame_free(&frame);
        return;
    }

    int convertedBufferSamples = static_cast<int>(bufferFrameCount * 2);
    uint8_t* converted_buffer = (uint8_t*)av_malloc(convertedBufferSamples * pwfx->nChannels * sizeof(float));
    if (!converted_buffer) {
        LogToUI("FFmpeg PlaybackLoop: failed to allocate converted audio buffer");
        av_packet_free(&packet);
        av_frame_free(&frame);
        return;
    }

    // Check filter graph availability
    bool use_filters = (filterGraph && filter_abuf && filter_asink);

    auto playback_start = std::chrono::steady_clock::now();
    auto last_elapsed_update = playback_start;
    auto lastDecodedAudioOutput = playback_start;
    constexpr double kStationArtworkDelaySeconds = 10.0;
    double renderedAudioSeconds = 0.0;
    bool stationArtworkDuePosted = false;
    bool reconnectAttemptsResetAfterStablePlayback = false;
    constexpr auto kStablePlaybackBeforeReconnectReset = std::chrono::seconds(5);
    constexpr auto kCodecErrorStormBeforeReconnect = std::chrono::seconds(5);
    constexpr auto kBadServerDataBeforeUrlReload = std::chrono::seconds(10);
    constexpr int kCodecErrorStormReconnectMinErrors = 10;


    int consecutive_errors = 0;
    const int MAX_CONSECUTIVE_ERRORS = 20;
    int logged_read_errors = 0;
    int logged_codec_errors = 0;
    int logged_swr_errors = 0;
    int logged_filter_errors = 0;
    int currentInputSampleRate = 0;
    AVSampleFormat currentInputSampleFormat = AV_SAMPLE_FMT_NONE;
    AVChannelLayout currentInputLayout = {};
    int sourceInputSampleRate = 0;
    AVSampleFormat sourceInputSampleFormat = AV_SAMPLE_FMT_NONE;
    AVChannelLayout sourceInputLayout = {};
    int pendingInputSampleRate = 0;
    AVSampleFormat pendingInputSampleFormat = AV_SAMPLE_FMT_NONE;
    AVChannelLayout pendingInputLayout = {};
    int pendingInputMatches = 0;
    bool audioInputProfileGateOpen = false;
    bool inputProfileMismatchReported = false;
    bool badServerDataStatusPosted = false;
    bool badServerDataActive = false;
    bool badServerDataReloadRequested = false;
    auto badServerDataStart = playback_start;
    int codecErrorStormCount = 0;
    bool codecErrorStormActive = false;
    bool codecErrorStormReported = false;
    auto codecErrorStormStart = playback_start;
    constexpr int kStableInputFramesBeforePlayback = 5;

    g_suppressFfmpegDecoderLog.store(false);
    g_audioStreamInfoAllowed.store(false);

    if (reconnect_attempts > 0 &&
        CopyStableAudioInputProfileForUrl(radioUrl,
            sourceInputSampleRate,
            sourceInputSampleFormat,
            sourceInputLayout)) {
        LogToUI("FFmpeg PlaybackLoop: restored stable audio frame profile for reconnect");
    }
    else if (codecCtx &&
        codecCtx->sample_rate > 0 &&
        codecCtx->sample_fmt >= 0 &&
        codecCtx->sample_fmt < AV_SAMPLE_FMT_NB &&
        GetCodecContextChannelLayout(codecCtx, &sourceInputLayout)) {
        sourceInputSampleRate = codecCtx->sample_rate;
        sourceInputSampleFormat = codecCtx->sample_fmt;
        //LogToUI("FFmpeg PlaybackLoop: fixed audio frame profile from codec context");
    }

    auto reset_codec_error_storm = [&](std::chrono::steady_clock::time_point now) {
        lastDecodedAudioOutput = now;
        codecErrorStormCount = 0;
        codecErrorStormActive = false;
        codecErrorStormReported = false;
        logged_codec_errors = 0;
        };

    auto post_bad_server_data_status = [&]() {
        if (!badServerDataStatusPosted) {
            PostFfmpegStatus(TrString("status.skipping_bad_server_data", L"Пропускаем битые данные от сервера..."));
            PostUiWideMessage(WM_APP_STREAM_INFO, L"");
            badServerDataStatusPosted = true;
        }
        };

    auto request_url_reload_after_bad_server_data = [&]() -> bool {
        LogToUI("FFmpeg PlaybackLoop: bad server data timeout, reloading URL");
        PostMessageW(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 1);
        badServerDataReloadRequested = true;
        return true;
        };

    auto note_bad_server_data = [&]() -> bool {
        const auto now = std::chrono::steady_clock::now();
        if (!badServerDataActive) {
            badServerDataActive = true;
            badServerDataStart = now;
        }

        post_bad_server_data_status();

        if (!badServerDataReloadRequested &&
            now - badServerDataStart >= kBadServerDataBeforeUrlReload &&
            now - lastDecodedAudioOutput >= kBadServerDataBeforeUrlReload) {
            return request_url_reload_after_bad_server_data();
        }

        return false;
        };

    auto note_codec_error = [&](const char* context, int errnum) -> bool {
        const auto now = std::chrono::steady_clock::now();
        if (!codecErrorStormActive) {
            codecErrorStormActive = true;
            codecErrorStormStart = now;
            codecErrorStormCount = 0;
        }
        ++codecErrorStormCount;
        audioInputProfileGateOpen = false;
        g_suppressFfmpegDecoderLog.store(true);
        g_audioStreamInfoAllowed.store(false);
        note_bad_server_data();
        av_channel_layout_uninit(&pendingInputLayout);
        pendingInputLayout = {};
        pendingInputSampleRate = 0;
        pendingInputSampleFormat = AV_SAMPLE_FMT_NONE;
        pendingInputMatches = 0;

        if (ShouldLogLimitedError(logged_codec_errors)) {
            LogFfmpegPlaybackError(context, errnum);
        }

        const bool reconnectErrorLimit =
            codecErrorStormCount >= kCodecErrorStormReconnectMinErrors;
        const bool reconnectStorm =
            now - codecErrorStormStart >= kCodecErrorStormBeforeReconnect;
        const bool reconnectNoDecodedAudio =
            now - lastDecodedAudioOutput >= kCodecErrorStormBeforeReconnect;
        if (reconnectErrorLimit && reconnectStorm && reconnectNoDecodedAudio && !codecErrorStormReported) {
            LogToUI("FFmpeg PlaybackLoop: codec error storm without decoded audio, waiting for valid packets");
            codecErrorStormReported = true;
        }

        return false;
        };

    auto are_layouts_equal = [](const AVChannelLayout& a, const AVChannelLayout& b) -> bool {
        return a.nb_channels > 0 && b.nb_channels > 0 &&
            av_channel_layout_compare(&a, &b) == 0;
        };

    auto reset_input_profile_mismatch = [&]() {
        inputProfileMismatchReported = false;
        };

    auto reset_pending_input_params = [&]() {
        av_channel_layout_uninit(&pendingInputLayout);
        pendingInputLayout = {};
        pendingInputSampleRate = 0;
        pendingInputSampleFormat = AV_SAMPLE_FMT_NONE;
        pendingInputMatches = 0;
        };

    auto apply_audio_chain_for_frame = [&](const AVFrame* decodedFrame,
        const AVChannelLayout& frameLayout) -> bool {
            SwrContext* newSwr = InitSwResampleForFrame(decodedFrame, pwfx);
            if (!newSwr && !CanBypassSwResampleFrame(decodedFrame, pwfx)) {
                LogToUI("FFmpeg PlaybackLoop: failed to reinitialize swr for changed audio frame");
                return false;
            }

            swr_free(&swr);
            swr = newSwr;

            av_channel_layout_uninit(&currentInputLayout);
            if (av_channel_layout_copy(&currentInputLayout, &frameLayout) < 0) {
                currentInputLayout = {};
                return false;
            }

            currentInputSampleRate = decodedFrame->sample_rate;
            currentInputSampleFormat = static_cast<AVSampleFormat>(decodedFrame->format);
            if (sourceInputSampleRate <= 0 ||
                sourceInputSampleFormat == AV_SAMPLE_FMT_NONE ||
                sourceInputLayout.nb_channels <= 0) {
                av_channel_layout_uninit(&sourceInputLayout);
                if (av_channel_layout_copy(&sourceInputLayout, &frameLayout) == 0) {
                    sourceInputSampleRate = currentInputSampleRate;
                    sourceInputSampleFormat = currentInputSampleFormat;
                    StoreStableAudioInputProfileForUrl(radioUrl,
                        sourceInputSampleRate,
                        sourceInputSampleFormat,
                        sourceInputLayout);
                }
                else {
                    sourceInputLayout = {};
                }
            }
            if (currentInputSampleRate > 0 &&
                currentInputSampleFormat != AV_SAMPLE_FMT_NONE &&
                currentInputLayout.nb_channels > 0) {
                StoreStableAudioInputProfileForUrl(radioUrl,
                    currentInputSampleRate,
                    currentInputSampleFormat,
                    currentInputLayout);
            }
            logged_swr_errors = 0;
            ResetRealtimeAudioDspState();
            audioInputProfileGateOpen = true;
            g_suppressFfmpegDecoderLog.store(false);
            g_audioStreamInfoAllowed.store(true);
            badServerDataStatusPosted = false;
            badServerDataActive = false;
            badServerDataReloadRequested = false;
            reset_input_profile_mismatch();
            reset_pending_input_params();

            //LogToUI("FFmpeg PlaybackLoop: stable audio frame profile accepted, swr configured");
            return true;
        };

    auto count_pending_input_profile = [&](const AVFrame* decodedFrame,
        AVSampleFormat frameFormat,
        const AVChannelLayout& frameLayout) -> bool {
            const bool sameAsPending =
                pendingInputSampleRate == decodedFrame->sample_rate &&
                pendingInputSampleFormat == frameFormat &&
                are_layouts_equal(pendingInputLayout, frameLayout);

            if (!sameAsPending) {
                reset_pending_input_params();
                if (av_channel_layout_copy(&pendingInputLayout, &frameLayout) < 0) {
                    return false;
                }
                pendingInputSampleRate = decodedFrame->sample_rate;
                pendingInputSampleFormat = frameFormat;
                pendingInputMatches = 1;
                return false;
            }

            ++pendingInputMatches;
            return pendingInputMatches >= kStableInputFramesBeforePlayback;
        };

    auto is_audio_frame_profile_allowed = [&](const AVFrame* decodedFrame) -> bool {
        if (!decodedFrame ||
            decodedFrame->sample_rate <= 0 ||
            decodedFrame->format < 0 ||
            decodedFrame->format >= AV_SAMPLE_FMT_NB) {
            audioInputProfileGateOpen = false;
            g_suppressFfmpegDecoderLog.store(true);
            g_audioStreamInfoAllowed.store(false);
            note_bad_server_data();
            reset_pending_input_params();
            return false;
        }

        AVChannelLayout frameLayout = {};
        if (!GetFrameChannelLayout(decodedFrame, &frameLayout)) {
            audioInputProfileGateOpen = false;
            g_suppressFfmpegDecoderLog.store(true);
            g_audioStreamInfoAllowed.store(false);
            note_bad_server_data();
            reset_pending_input_params();
            return false;
        }
        if (frameLayout.nb_channels <= 0 || frameLayout.nb_channels > 8) {
            audioInputProfileGateOpen = false;
            g_suppressFfmpegDecoderLog.store(true);
            g_audioStreamInfoAllowed.store(false);
            note_bad_server_data();
            reset_pending_input_params();
            av_channel_layout_uninit(&frameLayout);
            return false;
        }

        const AVSampleFormat frameFormat = static_cast<AVSampleFormat>(decodedFrame->format);
        const bool hasCurrentInput =
            currentInputSampleRate > 0 &&
            currentInputSampleFormat != AV_SAMPLE_FMT_NONE &&
            currentInputLayout.nb_channels > 0;
        const bool sameAsCurrent =
            hasCurrentInput &&
            currentInputSampleRate == decodedFrame->sample_rate &&
            currentInputSampleFormat == frameFormat &&
            are_layouts_equal(currentInputLayout, frameLayout);
        const bool hasSourceInput =
            sourceInputSampleRate > 0 &&
            sourceInputSampleFormat != AV_SAMPLE_FMT_NONE &&
            sourceInputLayout.nb_channels > 0;
        const bool sameAsSource =
            hasSourceInput &&
            sourceInputSampleRate == decodedFrame->sample_rate &&
            sourceInputSampleFormat == frameFormat &&
            are_layouts_equal(sourceInputLayout, frameLayout);

        if (audioInputProfileGateOpen && sameAsCurrent) {
            g_suppressFfmpegDecoderLog.store(false);
            g_audioStreamInfoAllowed.store(true);
            badServerDataStatusPosted = false;
            badServerDataActive = false;
            badServerDataReloadRequested = false;
            reset_input_profile_mismatch();
            reset_pending_input_params();
            av_channel_layout_uninit(&frameLayout);
            return true;
        }

        if (hasCurrentInput && !sameAsCurrent) {
            audioInputProfileGateOpen = false;
            g_suppressFfmpegDecoderLog.store(true);
            g_audioStreamInfoAllowed.store(false);
            note_bad_server_data();
            reset_pending_input_params();

            if (!inputProfileMismatchReported) {
                LogToUI("FFmpeg PlaybackLoop: decoded frame profile differs from fixed stream profile, waiting for fixed profile");
                inputProfileMismatchReported = true;
            }

            av_channel_layout_uninit(&frameLayout);
            return false;
        }

        if (!hasCurrentInput) {
            if (hasSourceInput && !sameAsSource) {
                g_suppressFfmpegDecoderLog.store(true);
                g_audioStreamInfoAllowed.store(false);
                note_bad_server_data();
                reset_pending_input_params();
                if (!inputProfileMismatchReported) {
                    LogToUI("FFmpeg PlaybackLoop: decoded frame profile differs from fixed stream profile, waiting for fixed profile");
                    inputProfileMismatchReported = true;
                }
                av_channel_layout_uninit(&frameLayout);
                return false;
            }

            bool stable = count_pending_input_profile(decodedFrame, frameFormat, frameLayout);
            bool ok = stable && apply_audio_chain_for_frame(decodedFrame, frameLayout);
            av_channel_layout_uninit(&frameLayout);
            return ok;
        }

        bool stable = count_pending_input_profile(decodedFrame, frameFormat, frameLayout);
        bool ok = stable && sameAsCurrent;
        if (ok) {
            audioInputProfileGateOpen = true;
            g_suppressFfmpegDecoderLog.store(false);
            g_audioStreamInfoAllowed.store(true);
            badServerDataStatusPosted = false;
            badServerDataActive = false;
            badServerDataReloadRequested = false;
            reset_input_profile_mismatch();
            reset_pending_input_params();
        }
        av_channel_layout_uninit(&frameLayout);
        return ok;
        };

    HRESULT hr0 = 0;

    PostMessage(g_hMainWnd, WM_APP_UPDATE_ICON, 0, 0);

    while (running.load()) {

        if (g_quit_flag.load())  break;
        if (badServerDataReloadRequested) break;

        if (!formatCtx) {// dummy error handling

            running.store(false);
            g_quit_flag.store(true);
            PostMessageW(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
            break;
        }

        int read_result = av_read_frame(formatCtx, packet);

        if (read_result < 0) {
            // Handle read errors
            if (g_quit_flag.load()) {
                break;
            }
            if (read_result == AVERROR_EXIT) {
                LogFfmpegPlaybackError("av_read_frame returned AVERROR_EXIT", read_result);
                break;
            }
            if (read_result == AVERROR_EOF) {
                LogFfmpegPlaybackError("av_read_frame returned EOF", read_result);
            }
            else if (read_result == AVERROR(EAGAIN)) {
                // Non‑blocking read would block; sleep a bit and retry
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                av_packet_unref(packet);
                continue;
            }
            else {
                consecutive_errors++;
                if (ShouldLogLimitedError(logged_read_errors) ||
                    consecutive_errors == MAX_CONSECUTIVE_ERRORS + 1) {
                    LogFfmpegPlaybackError("av_read_frame", read_result);
                }
                if (consecutive_errors > MAX_CONSECUTIVE_ERRORS) {

                    if (reconnect_attempts < MAX_RECONNECT_ATTEMPTS) {
                        // Wait before retrying??
                        PostFfmpegStatus(TrString("status.stream_read_error_reconnect", L"Ошибка чтения потока. Переподключение..."));
                        PostMessageW(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 1);
                        break;

                    }
                    else {
                        //слишком много ошибок
                        PostFfmpegStatus(TrString("status.stream_reconnect_attempts_exceeded", L"Ошибка потока: превышено число попыток переподключения"));
                        running.store(false);
                        g_quit_flag.store(true);
                        PostMessageW(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 0);
                        break;
                    }
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            av_packet_unref(packet);
            continue;
        }

        // Reset error counter on successful read
        consecutive_errors = 0;
        logged_read_errors = 0;

        // --- Elapsed time update (once per second) ---
        auto now = std::chrono::steady_clock::now();
        auto since_last = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_elapsed_update).count();

        if (since_last >= 1000) {
            last_elapsed_update = now;
            int64_t elapsed_sec = std::chrono::duration_cast<std::chrono::seconds>(
                now - playback_start).count();
            // WPARAM = секунды. Главное окно само форматирует строку.
            PostMessageW(g_hMainWnd, WM_APP_ELAPSED_TIME, static_cast<WPARAM>(elapsed_sec), 0);
        }

        // Defensive check for packet not being null
        if (packet && packet->stream_index == audioStreamIndex) {
            int sendRet = avcodec_send_packet(codecCtx, packet);

            if (sendRet == 0) {
                int receiveRet = 0;
                while ((receiveRet = avcodec_receive_frame(codecCtx, frame)) == 0) {

                    // Defensive check for frame data
                    if (!frame || !frame->data[0]) {
                        audioInputProfileGateOpen = false;
                        g_suppressFfmpegDecoderLog.store(true);
                        g_audioStreamInfoAllowed.store(false);
                        note_bad_server_data();
                        reset_pending_input_params();
                        av_frame_unref(frame);
                        if (badServerDataReloadRequested) break;
                        continue;
                    }

                    if (!is_audio_frame_profile_allowed(frame)) {
                        av_frame_unref(frame);
                        if (badServerDataReloadRequested) break;
                        continue;
                    }

                    // ДО КОНВЕРТАЦИИ пишем звук байт в байт, как в источнике.
                    if (g_is_recording.load()) {
                        // Для записи нам нужны оригинальные данные
                        // Определяем параметры аудио из фрейма
                        int frame_channels = frame->ch_layout.nb_channels;
                        int frame_sample_rate = frame->sample_rate;
                        // Копируем аудиоданные из фрейма
                        // В зависимости от формата фрейма преобразуем в float
                        std::vector<float> raw_audio_data;

                        if (frame->format == AV_SAMPLE_FMT_FLT ||
                            frame->format == AV_SAMPLE_FMT_FLTP) {
                            // Уже float формат
                            int total_samples = frame->nb_samples * frame_channels;
                            raw_audio_data.resize(total_samples);

							if (frame->format == AV_SAMPLE_FMT_FLT) { //уже то, что нужно
                                // Packed float - просто копируем
                                const float* src = (const float*)frame->data[0];
                                std::copy(src, src + total_samples, raw_audio_data.begin());
                            }
                            else {
                                // Planar float - нужно "интерливить"
                                for (int i = 0; i < frame->nb_samples; i++) {
                                    for (int ch = 0; ch < frame_channels; ch++) {
                                        const float* channel_data = (const float*)frame->extended_data[ch];
                                        raw_audio_data[i * frame_channels + ch] = channel_data[i];
                                    }
                                }
                            }
                        }
                        else {
                            // Нужно конвертировать в float AV_SAMPLE_FMT_FLT для записи
                            // Используем временный swr контекст для преобразования во float
                            SwrContext* record_swr = swr_alloc();
                            if (record_swr) {
                                AVChannelLayout in_layout = frame->ch_layout;
                                AVChannelLayout out_layout;
                                av_channel_layout_copy(&out_layout, &in_layout);

                                swr_alloc_set_opts2(&record_swr,
                                    &out_layout,
                                    AV_SAMPLE_FMT_FLT,  // Конвертируем во float для записи
                                    frame_sample_rate,
                                    &in_layout,
                                    (AVSampleFormat)frame->format,
                                    frame_sample_rate,
                                    0,
                                    nullptr);

                                if (swr_init(record_swr) >= 0) {
                                    int max_samples = frame->nb_samples + 256;
                                    std::vector<uint8_t> temp_buffer(max_samples * frame_channels * sizeof(float));
                                    uint8_t* out_data[1] = { temp_buffer.data() };

                                    int converted = swr_convert(record_swr,
                                        out_data, max_samples,
                                        (const uint8_t**)frame->data, frame->nb_samples);

                                    if (converted > 0) {
                                        int total_samples = converted * frame_channels;
                                        raw_audio_data.assign((float*)temp_buffer.data(),
                                            (float*)temp_buffer.data() + total_samples);
                                    }
                                    else if (converted < 0 && ShouldLogLimitedError(logged_swr_errors)) {
                                        LogFfmpegPlaybackError("record swr_convert", converted);
                                    }
                                }

                                swr_free(&record_swr);
                                av_channel_layout_uninit(&out_layout);
                            }
                        }

                        // Добавляем в очередь для записи
                        if (!raw_audio_data.empty()) {
                            // находится в file_recording.cpp
                            PushRecordingAudio(std::move(raw_audio_data), frame_sample_rate,
                                frame_channels, radioUrl, playbackGeneration);
                        }
                    }

                    int converted_count = 0;
                    int requiredConvertedSamples = frame->nb_samples;
                    if (swr) {
                        int64_t delayed = swr_get_delay(swr, frame->sample_rate);
                        requiredConvertedSamples = static_cast<int>(av_rescale_rnd(
                            delayed + frame->nb_samples,
                            pwfx->nSamplesPerSec,
                            frame->sample_rate,
                            AV_ROUND_UP));
                    }

                    if (requiredConvertedSamples > convertedBufferSamples) {
                        uint8_t* resized = (uint8_t*)av_realloc(
                            converted_buffer,
                            requiredConvertedSamples * pwfx->nChannels * sizeof(float));
                        if (!resized) {
                            running.store(false);
                            break;
                        }
                        converted_buffer = resized;
                        convertedBufferSamples = requiredConvertedSamples;
                    }

                    if (swr) {
                        uint8_t* out_data[1] = { converted_buffer };
                        converted_count = swr_convert(swr,
                            out_data, convertedBufferSamples,
                            (const uint8_t**)frame->data, frame->nb_samples);
                        if (converted_count < 0 && ShouldLogLimitedError(logged_swr_errors)) {
                            LogFfmpegPlaybackError("playback swr_convert", converted_count);
                        }
                    }
                    else if (frame->format == AV_SAMPLE_FMT_FLT && frame->data[0]) {
                        if (frame->nb_samples > convertedBufferSamples) {
                            uint8_t* resized = (uint8_t*)av_realloc(
                                converted_buffer,
                                frame->nb_samples * pwfx->nChannels * sizeof(float));
                            if (!resized) {
                                running.store(false);
                                break;
                            }
                            converted_buffer = resized;
                            convertedBufferSamples = frame->nb_samples;
                        }

                        converted_count = frame->nb_samples;
                        if (!converted_buffer) {
                            running.store(false);
                            break;
                        }
                        memcpy(converted_buffer,
                            frame->data[0],
                            converted_count * pwfx->nChannels * sizeof(float));
                    }

                    if (converted_count > 0) {
                        const auto decodedNow = std::chrono::steady_clock::now();
                        reset_codec_error_storm(decodedNow);
                        if (!reconnectAttemptsResetAfterStablePlayback &&
                            decodedNow - playback_start >= kStablePlaybackBeforeReconnectReset) {
                            reconnect_attempts = 0;
                            reconnectAttemptsResetAfterStablePlayback = true;
                            //LogToUI("FFmpeg PlaybackLoop: stable decoded playback, reconnect counter reset");
                        }
                        float* audio_data = (float*)converted_buffer;
                        int channels = pwfx->nChannels;
                        int total_samples = converted_count * channels;

                        /*DSP фильтры*/
                        if (g_enableLufsGainNormalizer) {
                            AnalyzeLufsGainNormalizer(audio_data, static_cast<size_t>(converted_count),
                                pwfx->nChannels, static_cast<int>(pwfx->nSamplesPerSec));
                        }

                        // Remove DC offset first so downstream stages see a clean signal
                        RemoveDCOffset(audio_data, static_cast<size_t>(converted_count),
                            pwfx->nChannels, static_cast<int>(pwfx->nSamplesPerSec));

                        if (g_enableLufsGainNormalizer) {
                            ApplyLufsGainNormalizer(audio_data, static_cast<size_t>(converted_count),
                                pwfx->nChannels, static_cast<int>(pwfx->nSamplesPerSec), playbackGeneration);
                        }

                        if (g_enableSpeechIntelligibilityCompressor) {
                            ProcessSpeechIntelligibilityCompressor(audio_data, static_cast<size_t>(converted_count), pwfx->nChannels, static_cast<int>(pwfx->nSamplesPerSec));
                        }

                         // Process through filter graph if available
                        if (use_filters) {
                            // Create AVFrame for filters
                            AVFrame* frame_for_filter = av_frame_alloc();
                            if (frame_for_filter) {
                                frame_for_filter->format = AV_SAMPLE_FMT_FLTP;
                                frame_for_filter->sample_rate = pwfx->nSamplesPerSec;
                                frame_for_filter->nb_samples = converted_count;

                                AVChannelLayout filter_layout = {};

                                if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                                    auto* wfex = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx);
                                    if (av_channel_layout_from_mask(&filter_layout, wfex->dwChannelMask) < 0) {
                                        av_channel_layout_default(&filter_layout, channels);
                                    }
                                }
                                else {
                                    av_channel_layout_default(&filter_layout, channels);
                                }

                                // Copy layout to frame
                                av_channel_layout_copy(&frame_for_filter->ch_layout, &filter_layout);

                                if (av_frame_get_buffer(frame_for_filter, 0) >= 0) {
                                    // Convert from FLT (packed) to FLTP (planar)
                                    float* src = audio_data;
                                    int filter_channels = frame_for_filter->ch_layout.nb_channels;
                                    int copy_channels = (std::min)(channels, filter_channels);

                                    for (int ch = 0; ch < copy_channels; ch++) {
                                        float* dst = (float*)frame_for_filter->extended_data[ch];
                                        for (int i = 0; i < converted_count; i++) {
                                            dst[i] = src[i * channels + ch];
                                        }
                                    }

                                    // Feed frame to filter graph
                                    int ret = av_buffersrc_add_frame(filter_abuf, frame_for_filter);
                                    if (ret < 0) {
                                        if (ShouldLogLimitedError(logged_filter_errors)) {
                                            LogFfmpegPlaybackError("av_buffersrc_add_frame", ret);
                                        }
                                    }
                                    else {
                                        // Get processed frame
                                        AVFrame* filtered_frame = av_frame_alloc();
                                        ret = av_buffersink_get_frame(filter_asink, filtered_frame);

                                        if (ret >= 0 && filtered_frame && filtered_frame->nb_samples > 0) {
                                            // Convert back from FLTP to FLT
                                            int filtered_channels = filtered_frame->ch_layout.nb_channels;
                                            int copy_back_channels = (std::min)(channels, filtered_channels);
                                            for (int i = 0; i < filtered_frame->nb_samples; i++) {
                                                for (int ch = 0; ch < copy_back_channels; ch++) {
                                                    float* channel_data = (float*)filtered_frame->extended_data[ch];
                                                    audio_data[i * channels + ch] = channel_data[i];
                                                }
                                            }
                                            av_frame_free(&filtered_frame);
                                        }
                                        else if (ret < 0) {
                                            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF &&
                                                ShouldLogLimitedError(logged_filter_errors)) {
                                                LogFfmpegPlaybackError("av_buffersink_get_frame", ret);
                                            }
                                            av_frame_free(&filtered_frame);
                                        }
                                        else {
                                            av_frame_free(&filtered_frame);
                                        }
                                    }
                                }
                                // Free layout
                                av_channel_layout_uninit(&filter_layout);
                                av_frame_free(&frame_for_filter);
                            }
                        }
                        /*DSP фильтры*/
                        if (g_enableDeepBass) {
                            ProcessDeepBass(audio_data, static_cast<size_t>(converted_count),
								pwfx->nChannels, static_cast<int>(pwfx->nSamplesPerSec), 0.2f); // 0.2f - сколько подмешивать deep bass enhancement
                        }
                        // wide stereo base
                        if (g_enableStereoWidth && pwfx->nChannels == 2) {
                            float stereoWidthFactor = 1.0f + (static_cast<float>(g_stereoWidthPercent) / 100.0f);
                            ProcessStereoWidth(audio_data, static_cast<size_t>(converted_count), pwfx->nChannels, stereoWidthFactor);
                        }
                        if (g_enableExciter) {
                            ProcessExciter(audio_data, static_cast<size_t>(converted_count),
                                pwfx->nChannels, static_cast<int>(pwfx->nSamplesPerSec), 0.55f);
                        }
                        // Apply limiter to processed data
                        constexpr float kFinalLimiterLimit = 0.97f;
                        if (g_enableLimiterGainRider) {
                            ApplyLimiterGainRider(audio_data, total_samples);
                        }
                        else {
                            ResetLimiterGainRider(false);
                        }
                        FinalLimiterActivity limiter_activity = ApplyFinalLimiter(audio_data, total_samples, kFinalLimiterLimit);// 0.97 - оставляем небольшой запас от полного клиппинга для более мягкого звучания
                        if (g_enableLimiterGainRider) {
                            UpdateLimiterGainRider(limiter_activity, total_samples,
                                static_cast<size_t>(converted_count),
                                static_cast<int>(pwfx->nSamplesPerSec));
                        }
               
                        int samples_written = 0;

                        while (samples_written < converted_count && running.load() && !g_quit_flag.load()) {
                            UINT32 padding = 0;

                            hr0 = audioClient->GetCurrentPadding(&padding);

                            if (hr0 == AUDCLNT_E_DEVICE_INVALIDATED) {
                                PostFfmpegStatus(TrString("status.audio_device_changed", L"Аудиоустройство изменено, переинициализация..."));
                                av_free(converted_buffer);
                                av_packet_free(&packet);
                                av_frame_free(&frame);

                                // Сохраняем старую частоту, чтобы сравнить потом
                                int old_sample_rate = pwfx ? pwfx->nSamplesPerSec : 0;

                                if (ReinitializeWASAPI(audioClient, renderClient, pwfx, bufferFrameCount)) {

                                    if (old_sample_rate > 0 && pwfx->nSamplesPerSec != old_sample_rate) {

                                        PostMessageW(g_hMainWnd, WM_APP_PLAYBACK_ERROR, (WPARAM)playbackGeneration, 1);

                                    }

                                    convertedBufferSamples = static_cast<int>(bufferFrameCount * 2);
                                    converted_buffer = (uint8_t*)av_malloc(convertedBufferSamples * pwfx->nChannels * sizeof(float));
                                    packet = av_packet_alloc();
                                    frame = av_frame_alloc();

                                    if (!converted_buffer || !packet || !frame) {
                                        LogToUI("PlaybackLoop: failed to reallocate buffers after device change");
                                        running.store(false);
                                        break;
                                    }
                                    continue;
                                    
                                }
                                else {
                                    LogToUI("PlaybackLoop: failed to reinitialize audio system after device change");
                                    running.store(false);
                                    break;
                                }
                            }
                            else if (FAILED(hr0)) {
                                LogToUI("PlaybackLoop: GetCurrentPadding failed, HRESULT=" + std::to_string(hr0));
                                running.store(false);
                                break;
                            }

                            UINT32 available = bufferFrameCount - padding;

                            if (available == 0) {
                                                        
                                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                continue;
                            }
   
                            UINT32 to_write = std::min(available, (UINT32)(converted_count - samples_written));
                            BYTE* pData = nullptr;

                            HRESULT hr = renderClient->GetBuffer(to_write, &pData);

                            if (SUCCEEDED(hr)) {
                                int bytes_to_copy = to_write * pwfx->nChannels * sizeof(float);
                                int offset = samples_written * pwfx->nChannels * sizeof(float);
                                memcpy(pData, converted_buffer + offset, bytes_to_copy);

                                const HRESULT releaseResult = renderClient->ReleaseBuffer(to_write, 0);
                                if (!stationArtworkDuePosted && SUCCEEDED(releaseResult) && pwfx->nSamplesPerSec > 0) {
                                    renderedAudioSeconds += static_cast<double>(to_write) / pwfx->nSamplesPerSec;
                                    if (renderedAudioSeconds >= kStationArtworkDelaySeconds && g_hMainWnd) {
                                        auto* sourceUrl = new std::wstring(utf8_to_wstring(radioUrl));
                                        stationArtworkDuePosted = PostMessageW(g_hMainWnd, WM_APP_STATION_ARTWORK_DUE,
                                            playbackGeneration, reinterpret_cast<LPARAM>(sourceUrl)) != FALSE;
                                        if (!stationArtworkDuePosted) delete sourceUrl;
                                    }
                                }

                                if (showcqt_running.load()) {
                                    const float* showcqt_data = audio_data + (size_t)samples_written * pwfx->nChannels;
                                    ProcessAudioForShowCQT(showcqt_data, (int)to_write, pwfx->nSamplesPerSec, pwfx->nChannels);
                                }

                                samples_written += to_write;

                            }
                            else {
                                LogToUI("PlaybackLoop: renderClient GetBuffer failed, HRESULT=" + std::to_string(hr));
                                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            }
                        }

                    }
                    
                }
                if (receiveRet != AVERROR(EAGAIN) && receiveRet != AVERROR_EOF) {
                    note_codec_error("avcodec_receive_frame", receiveRet);
                }
            }
            else if (sendRet != AVERROR(EAGAIN) && sendRet != AVERROR_EOF) {
                note_codec_error("avcodec_send_packet", sendRet);
            }
            
        }

        av_packet_unref(packet);
        if (badServerDataReloadRequested) break;
    }

    PostMessage(g_hMainWnd, WM_APP_UPDATE_ICON, 0, 0);
    // Cleanup

    av_free(converted_buffer);
    av_packet_free(&packet);
    av_frame_free(&frame);
    av_channel_layout_uninit(&currentInputLayout);
    av_channel_layout_uninit(&sourceInputLayout);
    av_channel_layout_uninit(&pendingInputLayout);
    g_suppressFfmpegDecoderLog.store(false);
    g_audioStreamInfoAllowed.store(false);

    if (pwfx)
    {
        CoTaskMemFree(pwfx);
        pwfx = nullptr;
    }

    if (renderClient)
        renderClient->Release();

    if (audioClient) {
        audioClient->Stop();
        audioClient->Reset();
        audioClient->Release();
        audioClient = nullptr;
    }
}

void ProcessAudioForShowCQT(const float* audio_data, int samples, int sample_rate, int channels) {
    if (!showcqt_running.load() || !showcqt_processing_enabled.load(std::memory_order_relaxed) ||
        !audio_data || samples <= 0 || sample_rate <= 0 || channels <= 0) return;

    std::unique_lock<std::mutex> lock(showcqt_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return;
    }

    if (showcqt_sample_rate != sample_rate) {
        showcqt_audio_buffer.clear();
        showcqt_audio_read_pos = 0;
    }

    showcqt_sample_rate = sample_rate;

    const int samples_per_frame = (std::max)(1, (int)((double)sample_rate / SHOWCQT_FPS));
    size_t max_buffer = (size_t)samples_per_frame * SHOWCQT_VIS_CHANNELS * SHOWCQT_BUFFER_FRAMES;
    max_buffer -= max_buffer % SHOWCQT_VIS_CHANNELS;

    const int max_samples = (int)(max_buffer / SHOWCQT_VIS_CHANNELS);
    if (samples > max_samples) {
        audio_data += (size_t)(samples - max_samples) * channels;
        samples = max_samples;
    }

    std::vector<float> stereo_audio;
    const float* cqt_audio = audio_data;
    const size_t cqt_float_count = (size_t)samples * SHOWCQT_VIS_CHANNELS;

    if (channels != SHOWCQT_VIS_CHANNELS) {
        stereo_audio.resize(cqt_float_count);
        for (int i = 0; i < samples; ++i) {
            const float left = audio_data[(size_t)i * channels];
            const float right = (channels > 1) ? audio_data[(size_t)i * channels + 1] : left;
            stereo_audio[(size_t)i * SHOWCQT_VIS_CHANNELS] = left;
            stereo_audio[(size_t)i * SHOWCQT_VIS_CHANNELS + 1] = right;
        }
        cqt_audio = stereo_audio.data();
    }

    if (cqt_float_count >= max_buffer) {
        showcqt_audio_buffer.assign(
            cqt_audio + (cqt_float_count - max_buffer),
            cqt_audio + cqt_float_count
        );
        showcqt_audio_read_pos = 0;
    }
    else {
        showcqt_audio_buffer.insert(showcqt_audio_buffer.end(),
            cqt_audio, cqt_audio + cqt_float_count);

        const size_t available = (showcqt_audio_read_pos < showcqt_audio_buffer.size())
            ? showcqt_audio_buffer.size() - showcqt_audio_read_pos
            : 0;

        if (available > max_buffer) {
            size_t drop = available - max_buffer;
            drop -= drop % SHOWCQT_VIS_CHANNELS;
            showcqt_audio_read_pos += drop;

            showcqt_audio_buffer.erase(
                showcqt_audio_buffer.begin(),
                showcqt_audio_buffer.begin() + showcqt_audio_read_pos
            );
            showcqt_audio_read_pos = 0;
        }
    }
}


// Инициализация showcqt - только запускает поток
void InitShowCQT() {
    if (showcqt_running.load()) {
        return;
    }

    if (showcqt_thread.joinable()) {
        showcqt_thread.join();
    }

    // Теперь безопасно запускать новый поток.
    showcqt_running.store(true);
    showcqt_thread = std::thread(ShowCQTThread);
}

void CleanupShowCQT() {
    showcqt_running.store(false);
}

void ClearShowCQTAudioBuffer()
{
    std::lock_guard<std::mutex> lock(showcqt_mutex);
    showcqt_audio_buffer.clear();
    showcqt_audio_read_pos = 0;
}

void SetShowCQTProcessingEnabled(bool enabled) {
    showcqt_processing_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) ClearShowCQTAudioBuffer();
}

// Эта функция будет вызываться ИЗ потока ShowCQTTh
static bool InitShowCQTFilterGraph(int sample_rate) {
    if (showcqt_filter_graph) {
        avfilter_graph_free(&showcqt_filter_graph);
        showcqt_filter_graph = nullptr;
        showcqt_buffersrc = nullptr;
        showcqt_buffersink = nullptr;
    }

    showcqt_filter_graph = avfilter_graph_alloc();
    if (!showcqt_filter_graph) {
        return false;
    }

    char filter_descr[512];
    snprintf(filter_descr, sizeof(filter_descr),
        "showcqt=s=%dx%d:fps=%d:sono_h=0:axis_h=0:sono_g=7:"
        "timeclamp=0.3:bar_g=3:sono_v=32,format=yuv420p",
        SHOWCQT_WIDTH, SHOWCQT_HEIGHT, SHOWCQT_FPS);

    const AVFilter* abuffer = avfilter_get_by_name("abuffer");
    char args[512] = { 0 };
    snprintf(args, sizeof(args),
        "sample_rate=%d:sample_fmt=fltp:channel_layout=stereo", sample_rate);

    int ret = avfilter_graph_create_filter(&showcqt_buffersrc, abuffer, "in", args, NULL, showcqt_filter_graph);
    if (ret < 0) {
        avfilter_graph_free(&showcqt_filter_graph);
        showcqt_filter_graph = nullptr;
        return false;
    }

    const AVFilter* buffersink = avfilter_get_by_name("buffersink");
    ret = avfilter_graph_create_filter(&showcqt_buffersink, buffersink, "out", NULL, NULL, showcqt_filter_graph);
    if (ret < 0) {
        avfilter_graph_free(&showcqt_filter_graph);
        showcqt_filter_graph = nullptr;
        showcqt_buffersrc = nullptr;
        return false;
    }

    AVFilterInOut* outputs = avfilter_inout_alloc();
    AVFilterInOut* inputs = avfilter_inout_alloc();
    outputs->name = av_strdup("in");
    outputs->filter_ctx = showcqt_buffersrc;
    outputs->pad_idx = 0;
    outputs->next = NULL;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = showcqt_buffersink;
    inputs->pad_idx = 0;
    inputs->next = NULL;

    ret = avfilter_graph_parse_ptr(showcqt_filter_graph, filter_descr, &inputs, &outputs, NULL);
    if (ret < 0) {
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        avfilter_graph_free(&showcqt_filter_graph);
        showcqt_filter_graph = nullptr;
        showcqt_buffersrc = nullptr;
        showcqt_buffersink = nullptr;
        return false;
    }
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);

    ret = avfilter_graph_config(showcqt_filter_graph, NULL);
    if (ret < 0) {
        avfilter_graph_free(&showcqt_filter_graph);
        showcqt_filter_graph = nullptr;
        showcqt_buffersrc = nullptr;
        showcqt_buffersink = nullptr;
        return false;
    }

    return true;
}
SpectrumStyle GetShowCQTStyle()
{
    return showcqt_style.load(std::memory_order_relaxed);
}

void SetShowCQTStyle(SpectrumStyle style)
{
    showcqt_style.store(style, std::memory_order_relaxed);
}

void SetShowCQTCompactMode(bool compact)
{
    showcqt_compact_mode.store(compact, std::memory_order_relaxed);
}

static void DrawFluentSpectrum(SDL_Renderer* renderer, const AVFrame& frame, int width, int height)
{
    // The ShowCQT luma plane already contains the frequency bars.
    constexpr int maxBars = 144;
    const int barLimit = (std::min)(maxBars, frame.width);
    if (barLimit <= 0) return;
    const int pitch = (std::max)(2, (width + barLimit - 1) / barLimit);
    const int barWidth = pitch * 2 / 3;
    const int gap = pitch - barWidth;
    // Keep pixel spacing uniform and center the unused width at the edges.
    const int barCount = (std::min)(barLimit, (width + gap) / pitch);
    const int startX = (width - barCount * pitch + gap) / 2;
    SDL_Rect bars[maxBars];
    int count = 0;
    for (int i = 0; i < barCount; ++i) {
        const int leftSample = i * frame.width / barCount;
        const int rightSample = (i + 1) * frame.width / barCount;
        int top = 0;
        for (; top < frame.height; ++top) {
            const uint8_t* luma = frame.data[0] + top * frame.linesize[0];
            if (std::any_of(luma + leftSample, luma + rightSample, [](uint8_t pixel) { return pixel > 36; })) break;
        }
        const int barHeight = (frame.height - top) * height / frame.height;
        if (barHeight == 0) continue;
        bars[count++] = { startX + i * pitch, height - barHeight, barWidth, barHeight };
    }
    SDL_SetRenderDrawColor(renderer, 12, 22, 24, 255);
    SDL_RenderClear(renderer);
    SDL_SetRenderDrawColor(renderer, 111, 182, 189, 255);
    SDL_RenderFillRects(renderer, bars, count);
}

// Поток, который управляет всем жизненным циклом SDL
void ShowCQTThread() {

    HWND hSSdl = GetDlgItem(g_hMainWnd, IDC_STATIC_SDL);

    // создаём SDL-окно без позиционирования
    SDL_Window* showcqt_window = SDL_CreateWindow("ShowCQT Visualization",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        SHOWCQT_WIDTH, SHOWCQT_HEIGHT,
        SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
    if (!showcqt_window) {

        showcqt_running.store(false);
        return;
    }

    // получаем HWND SDL-окна
    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
    if (!SDL_GetWindowWMInfo(showcqt_window, &wmInfo)) {
        // обработка ошибки
    }
    HWND hwndSDL = wmInfo.info.win.window;
    RECT rc = {};
    GetClientRect(hSSdl, &rc);
    bool compact = showcqt_compact_mode.load(std::memory_order_relaxed);
    bool segments = GetShowCQTStyle() == SpectrumStyle::Segments;
    int targetW = (std::max)(1, static_cast<int>(rc.right));
    int targetH = (std::max)(1, static_cast<int>(rc.bottom));
    // сделаем SDL-окно дочерним контролу (встраивание)
    SetParent(hwndSDL, hSSdl);
    SetWindowLong(hwndSDL, GWL_STYLE, WS_CHILD | WS_VISIBLE);
    SetWindowPos(hwndSDL, HWND_TOP, 0, 0, targetW, targetH, SWP_HIDEWINDOW);

    ShowWindow(hwndSDL, SW_SHOW);

    showcqt_renderer = SDL_CreateRenderer(showcqt_window, -1, SDL_RENDERER_ACCELERATED);
    if (!showcqt_renderer) {
       
        SDL_DestroyWindow(showcqt_window);
        showcqt_running.store(false);
        return;
    }
    SDL_RenderSetLogicalSize(showcqt_renderer, targetW, targetH);
    FluentCornerMask spectrumCorners;
    COLORREF surfaceColor = g_fluentSurfaceColor.load(std::memory_order_relaxed);
    int cornerRadius = MulDiv(kFluentMediaCornerRadius, GetDpiForWindow(hSSdl), 96);
    const auto presentSpectrum = [&] {
        if (!compact) {
            BlendFluentCorners(showcqt_renderer, spectrumCorners, targetW, targetH, cornerRadius, surfaceColor);
        }
        SDL_RenderPresent(showcqt_renderer);
    };
    const auto clearSpectrum = [&] {
        SDL_SetRenderDrawColor(showcqt_renderer, segments ? 12 : 0, segments ? 22 : 0, segments ? 24 : 0, 255);
        SDL_RenderClear(showcqt_renderer);
        presentSpectrum();
    };
    clearSpectrum();

    showcqt_texture = SDL_CreateTexture(showcqt_renderer, SDL_PIXELFORMAT_IYUV, SDL_TEXTUREACCESS_STREAMING, SHOWCQT_WIDTH, SHOWCQT_HEIGHT);
    if (!showcqt_texture) {
       
        SDL_DestroyRenderer(showcqt_renderer);
        SDL_DestroyWindow(showcqt_window);
        showcqt_running.store(false);
        return;
    }

    showcqt_frame = av_frame_alloc();
    if (!showcqt_frame) {
    
        SDL_DestroyTexture(showcqt_texture);
        SDL_DestroyRenderer(showcqt_renderer);
        SDL_DestroyWindow(showcqt_window);
        showcqt_running.store(false);
        return;
    }

    SDL_Event event;
    const double frame_delay = 1000.0 / SHOWCQT_FPS;
    double next_frame_time = (double)SDL_GetTicks();
    int current_initialized_rate = 44100;

    {
        std::lock_guard<std::mutex> lock(showcqt_mutex);
        current_initialized_rate = showcqt_sample_rate;
    }

    if (!InitShowCQTFilterGraph(current_initialized_rate)) {
        showcqt_running.store(false);
    }

    while (showcqt_running.load()) {

        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT ) {
                showcqt_running.store(false);
                break;
            }
            const Uint32 showcqtWindowId = SDL_GetWindowID(showcqt_window);
            if (event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == showcqtWindowId) {
                SDL_CaptureMouse(SDL_TRUE);
                PostMessageW(g_hMainWnd, WM_APP_COMPACT_SPECTRUM_DRAG, kCompactSpectrumDragBegin, 0);
            }
            else if (event.type == SDL_MOUSEMOTION &&
                event.motion.windowID == showcqtWindowId &&
                (event.motion.state & SDL_BUTTON_LMASK) != 0) {
                PostMessageW(g_hMainWnd, WM_APP_COMPACT_SPECTRUM_DRAG, kCompactSpectrumDragMove, 0);
            }
            else if (event.type == SDL_MOUSEBUTTONUP &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == showcqtWindowId) {
                SDL_CaptureMouse(SDL_FALSE);
                PostMessageW(g_hMainWnd, WM_APP_COMPACT_SPECTRUM_DRAG, kCompactSpectrumDragEnd, 0);
            }
        }

        if (!showcqt_running.load()) break;

        if (!showcqt_processing_enabled.load(std::memory_order_relaxed)) {
            next_frame_time = (double)SDL_GetTicks() + frame_delay;
            SDL_Delay(10);
            continue;
        }

        const bool nextCompact = showcqt_compact_mode.load(std::memory_order_relaxed);
        const bool nextSegments = GetShowCQTStyle() == SpectrumStyle::Segments;
        bool clear = compact != nextCompact || segments != nextSegments;
        compact = nextCompact;
        segments = nextSegments;

        RECT parentClient = {};
        if (GetClientRect(hSSdl, &parentClient)) {
            const int parentW = parentClient.right - parentClient.left;
            const int parentH = parentClient.bottom - parentClient.top;
            if (parentW > 0 && parentH > 0 && (parentW != targetW || parentH != targetH)) {
                targetW = parentW;
                targetH = parentH;
                SDL_SetWindowSize(showcqt_window, targetW, targetH);
                SetWindowPos(hwndSDL, HWND_TOP, 0, 0, targetW, targetH,
                    SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
                SDL_RenderSetLogicalSize(showcqt_renderer, targetW, targetH);
                cornerRadius = MulDiv(kFluentMediaCornerRadius, GetDpiForWindow(hSSdl), 96);
                clear = true;
            }
        }
        const COLORREF nextSurfaceColor = g_fluentSurfaceColor.load(std::memory_order_relaxed);
        if (!compact && surfaceColor != nextSurfaceColor) clear = true;
        surfaceColor = nextSurfaceColor;
        if (clear) clearSpectrum();

        // 2. Check if it's time to render a new frame
        const double now = (double)SDL_GetTicks();

        if (now >= next_frame_time) {

            int frame_sample_rate = current_initialized_rate;
            int samples_per_frame = (std::max)(1, (int)((double)frame_sample_rate / SHOWCQT_FPS));
            bool frame_filled = false;
            bool need_reinit = false;

            AVFrame* audio_frame = av_frame_alloc();
            if (audio_frame) {
                audio_frame->format = AV_SAMPLE_FMT_FLTP;
                audio_frame->sample_rate = frame_sample_rate;
                audio_frame->nb_samples = samples_per_frame; // ВАЖНО: ровно один кадр

                AVChannelLayout stereo_layout;
                av_channel_layout_default(&stereo_layout, SHOWCQT_VIS_CHANNELS);
                av_channel_layout_copy(&audio_frame->ch_layout, &stereo_layout);

                if (av_frame_get_buffer(audio_frame, 0) >= 0) {
                    {
                        std::lock_guard<std::mutex> lock(showcqt_mutex);
                        if (showcqt_sample_rate != current_initialized_rate) {
                            current_initialized_rate = showcqt_sample_rate;
                            showcqt_audio_buffer.clear();
                            showcqt_audio_read_pos = 0;
                            need_reinit = true;
                        }
                        else {
                            const size_t floats_per_frame = (size_t)samples_per_frame * SHOWCQT_VIS_CHANNELS;
                            const size_t available = (showcqt_audio_read_pos < showcqt_audio_buffer.size())
                                ? showcqt_audio_buffer.size() - showcqt_audio_read_pos
                                : 0;

                            if (available >= floats_per_frame) {
                                const float* src = showcqt_audio_buffer.data() + showcqt_audio_read_pos;

                                for (int ch = 0; ch < SHOWCQT_VIS_CHANNELS; ch++) {
                                    float* dst = (float*)audio_frame->extended_data[ch];
                                    for (int i = 0; i < samples_per_frame; i++) {
                                        dst[i] = src[(size_t)i * SHOWCQT_VIS_CHANNELS + ch];
                                    }
                                }

                                showcqt_audio_read_pos += floats_per_frame;
                                if (showcqt_audio_read_pos >= showcqt_audio_buffer.size() / 2) {
                                    showcqt_audio_buffer.erase(
                                        showcqt_audio_buffer.begin(),
                                        showcqt_audio_buffer.begin() + showcqt_audio_read_pos
                                    );
                                    showcqt_audio_read_pos = 0;
                                }

                                frame_filled = true;
                            }
                        }
                    }

                    if (need_reinit) {
                        if (!InitShowCQTFilterGraph(current_initialized_rate)) {
                            showcqt_running.store(false);
                        }
                    }
                    else if (frame_filled && showcqt_filter_graph && av_buffersrc_add_frame(showcqt_buffersrc, audio_frame) >= 0) {
                        while (av_buffersink_get_frame(showcqt_buffersink, showcqt_frame) >= 0) {
                            if (segments) {
                                DrawFluentSpectrum(showcqt_renderer, *showcqt_frame, targetW, targetH);
                            }
                            else {
                                SDL_UpdateYUVTexture(showcqt_texture, NULL,
                                    showcqt_frame->data[0], showcqt_frame->linesize[0],
                                    showcqt_frame->data[1], showcqt_frame->linesize[1],
                                    showcqt_frame->data[2], showcqt_frame->linesize[2]);
                                SDL_SetRenderDrawColor(showcqt_renderer, 0, 0, 0, 255);
                                SDL_RenderClear(showcqt_renderer);
                                SDL_RenderCopy(showcqt_renderer, showcqt_texture, NULL, NULL);
                            }
                            presentSpectrum();

                            av_frame_unref(showcqt_frame);
                        }
                    }
                }

                av_channel_layout_uninit(&stereo_layout);
                av_frame_free(&audio_frame);
            }

            next_frame_time += frame_delay;
            if (now > next_frame_time + frame_delay) {
                next_frame_time = now + frame_delay;
            }
        }

        SDL_Delay(1);
    }

    if (showcqt_frame) av_frame_free(&showcqt_frame);
    if (showcqt_filter_graph) avfilter_graph_free(&showcqt_filter_graph);
    if (showcqt_texture) SDL_DestroyTexture(showcqt_texture);
    if (showcqt_renderer) SDL_DestroyRenderer(showcqt_renderer);
    if (showcqt_window) SDL_DestroyWindow(showcqt_window);

    showcqt_window = nullptr;
    showcqt_renderer = nullptr;
    showcqt_texture = nullptr;
    showcqt_frame = nullptr;
    showcqt_filter_graph = nullptr;

}

// Function to manage filters
void UpdateFilterSettings() {

    if (!filterGraph) return;

    float volume = current_volume.load();
    // Update volume - pass only numeric value
    char vol_str[32];
    snprintf(vol_str, sizeof(vol_str), "%.2f", volume); // Only number, without "volume="
    int ret = avfilter_graph_send_command(filterGraph, "postVol", "volume", vol_str, nullptr, 0, 0);
    if (ret < 0) {
        //LogToUI("Error changing volume: " + av_error_string(ret));
    }

    for (int band = 0; band < kParametricEqBandCount; ++band) {
        char target[16] = {};
        snprintf(target, sizeof(target), "peq%d", band);

        char gain_str[32] = {};
        snprintf(gain_str, sizeof(gain_str), "%.3f", g_parametricEqGainDb[band].load());
        ret = avfilter_graph_send_command(filterGraph, target, "g", gain_str, nullptr, 0, 0);
        if (ret < 0) {
            //LogToUI("Error changing equalizer gain: " + av_error_string(ret));
        }

        char q_str[32] = {};
        snprintf(q_str, sizeof(q_str), "%.3f", g_parametricEqQ[band].load());
        ret = avfilter_graph_send_command(filterGraph, target, "w", q_str, nullptr, 0, 0);
        if (ret < 0) {
            //LogToUI("Error changing equalizer Q: " + av_error_string(ret));
        }
    }
}


