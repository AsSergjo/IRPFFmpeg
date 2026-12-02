#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "cover_art.h"

inline constexpr UINT WM_APP_LOCAL_LIBRARY = WM_APP + 23;
inline constexpr UINT WM_APP_LOCAL_PLAYBACK = WM_APP + 24;
inline constexpr UINT WM_APP_LOCAL_COVER = WM_APP + 25;
inline constexpr int kLocalThumbnailSize = 64;
inline constexpr uint32_t kLocalMaxFolders = 1024;
inline constexpr size_t kLocalMaxPathChars = 32767;
extern std::vector<std::wstring> g_localFolders;
extern std::wstring g_lastLocalFolder;

struct LocalTrackInfo {
    std::wstring title, artist, album;
    int durationSeconds = 0;
    std::vector<uint8_t> artwork;
    std::vector<uint32_t> thumbnail;
};

struct LocalLibraryUpdate {
    enum class Kind { Scan, Track };
    Kind kind = Kind::Scan;
    unsigned revision = 0;
    std::wstring path;
    bool accessible = false;
    std::vector<std::wstring> folders;
    std::vector<std::wstring> files;
    LocalTrackInfo info;
};

bool SameLocalPath(const std::wstring& first, const std::wstring& second);
void RequestLocalFolderScan(HWND window, unsigned revision, const std::wstring& folder,
    const std::wstring& restoreRoot = {});
void RequestLocalTrackInfo(HWND window, unsigned revision, std::vector<std::wstring> files);
std::vector<LocalLibraryUpdate> TakeLocalLibraryUpdates();
void ShutdownLocalLibrary();

enum class LocalCoverStatus {
    Preview, Saved, MissingTags, AlreadyPresent, NoImage, Busy, Changed, Unsupported, Failed
};

struct LocalCoverFileInfo {
    std::wstring path;
    std::wstring title, artist, album;
    BY_HANDLE_FILE_INFORMATION source{};
};

struct LocalCoverPreview : LocalCoverFileInfo {
    LocalArtworkImage image;
};

struct LocalCoverResult {
    LocalCoverStatus status = LocalCoverStatus::Failed;
    std::shared_ptr<const LocalCoverPreview> preview;
    std::vector<uint32_t> thumbnail;
    std::wstring recoveryPath;
    LocalArtworkCandidates candidates;
};

enum class LocalCoverOperation { Find, Next, Save };

struct LocalCoverRequest {
    LocalCoverOperation operation;
    std::wstring path;
    std::shared_ptr<const LocalCoverPreview> selection;
    LocalArtworkCandidates candidates;
};

bool SupportsLocalCoverEditing(const std::wstring& path);
UINT_PTR RequestLocalCover(HWND dialog, LocalCoverRequest request);
bool TakeLocalCoverResult(UINT_PTR token, LocalCoverResult& result);
void CancelLocalCover(UINT_PTR token);

struct LocalTrackQueue {
    std::wstring rootFolder;
    std::vector<std::wstring> files;
    int index = -1;
    bool removed = false;

    bool CanStep(int direction) const;
    const std::wstring* Current() const;
};

struct LocalPlaybackUpdate {
    enum class Kind { Ready, Position, End, FileError, OutputError };
    Kind kind;
    unsigned long generation;
    LocalTrackInfo info;
    int seconds = 0;
};

// Effects are captured on the UI thread; volume and EQ are already atomic.
void UpdateLocalPlaybackEffects();
// Worker lifetime is owned by the main playback command thread.
void StartLocalPlaybackWorker(HWND window, std::wstring path, unsigned long generation);
void CancelLocalPlaybackWorker();
void StopLocalPlaybackWorker(bool keepSpectrum = false);
std::vector<LocalPlaybackUpdate> TakeLocalPlaybackUpdates();
