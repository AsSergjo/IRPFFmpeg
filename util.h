#pragma once
#define NOMINMAX
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <SDL.h>
#include <SDL_image.h>
#include <SDL_syswm.h>
#include <atomic>
#include <shlwapi.h>

#ifndef UTIL_H
#define UTIL_H

inline constexpr char kRadioUserAgent[] = "VLC/3.0.23 LibVLC/3.0.23";

std::wstring utf8_to_wstring(const std::string& str);
std::string wstring_to_utf8(const std::wstring& wstr);
std::string url_encode(const std::string& value);
std::wstring url_decode(const std::wstring& str);
HRESULT download_file(const std::wstring& url, const std::wstring& file_path, int timeout, size_t maxBytes = 0);
std::wstring ResolveStationNameFromUrl(const std::wstring& url);
std::string av_error_string(int errnum);

#endif // UTIL_H

struct StationTrack {
    std::wstring title;
    std::wstring artist;
};

// Структура для хранения информации о каждом элементе плейлиста
struct PlaylistItem {
    std::wstring name;
    std::wstring name_icy;
    bool disable_name_icy = false;
    std::wstring url;
    std::wstring logo;
    StationTrack lastTrack;
    std::string m3uLeading, m3uProperties, m3uBetween;
};

// Функция для загрузки плейлиста из файла
struct PlaylistFileText {
    std::string header = "#EXTM3U";
    std::string trailing;
    bool editable = true;
};
bool loadPlaylist(const std::wstring& filename, std::vector<PlaylistItem>& playlist, PlaylistFileText& text);
std::string SerializeStationPlaylist(const std::vector<PlaylistItem>& stations, const PlaylistFileText& text);

inline constexpr wchar_t kDefaultStationPlaylist[] = L"playlist.m3u";
inline constexpr uint32_t kMaxStationPlaylists = 256;
struct SavedStationPlaylist {
    std::wstring path, selectedUrl;
    std::vector<PlaylistItem> stations;
};
struct StationPlaylistCatalog {
    bool configured = false;
    std::wstring lastOpened, lastRadioPlaylist, lastRadioUrl;
    std::vector<SavedStationPlaylist> entries;
};

enum class MainListTab : uint8_t { Stations, History, Folders };
struct MainBrowseState {
    MainListTab tab = MainListTab::Stations;
    std::wstring stationPlaylist, localFolder, localTrack;
};

// Functions for saving/loading to/from app.dat
bool loadPlaylistFromDat(const std::wstring& filename, std::vector<PlaylistItem>& playlist, int& selectedIndex,
    StationPlaylistCatalog& catalog, std::optional<MainBrowseState>& browseState);
void savePlaylistToDat(const std::wstring& filename, const std::vector<PlaylistItem>& playlist, int selectedIndex,
    const StationPlaylistCatalog& catalog, const MainBrowseState& browseState);

// Функция для отрисовки изображения
enum class CoverArtworkKind { TrackCover, StationLogo, LocalPlaceholder };
bool redrawCoverImage(HWND hDlg);
bool initCoverRenderer(HWND hDlg, const char* coverFile, CoverArtworkKind kind,
    const std::vector<uint8_t>* embedded = nullptr);
bool reloadCoverTexture(const char* coverFile, CoverArtworkKind kind,
    const std::vector<uint8_t>* embedded = nullptr);
void ClearCoverArtwork();
void resetCoverRenderer();
HWND getCoverRendererWindow();
void SetShowCQTProcessingEnabled(bool enabled);
void ClearShowCQTAudioBuffer();
enum class SpectrumStyle { Segments = 0, Fire = 1 };
SpectrumStyle GetShowCQTStyle();
void SetShowCQTStyle(SpectrumStyle style);
void SetShowCQTCompactMode(bool compact);
inline constexpr int kFluentMediaCornerRadius = 4;
void SetFluentSurfaceColor(COLORREF color);
// Logging function
void LogToUI(const std::string& message);
// Функция для очистки ресурсов SDL
void cleanupSDL();
void ResetMetadataCaches(bool resetDisplayedBitrate = true);
