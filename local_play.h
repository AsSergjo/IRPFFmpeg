#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "cover_art.h"

inline constexpr UINT WM_APP_LOCAL_LIBRARY = WM_APP + 23;
inline constexpr UINT WM_APP_LOCAL_PLAYBACK = WM_APP + 24;
inline constexpr UINT WM_APP_LOCAL_COVER = WM_APP + 25;
inline constexpr UINT WM_APP_LOCAL_WAVEFORM = WM_APP + 27;
inline constexpr UINT WM_APP_LOCAL_COVER_TAGS = WM_APP + 28;
inline constexpr UINT WM_APP_LOCAL_COVER_STOPPED = WM_APP + 29;
inline constexpr int kLocalThumbnailSize = 64;
inline constexpr uint32_t kLocalMaxFolders = 1024;
inline constexpr size_t kLocalMaxPathChars = 32767;
inline constexpr bool kAllowLocalLufsWithPreGain = false;
extern std::vector<std::wstring> g_localFolders;
extern std::wstring g_lastLocalFolder;
extern bool g_enableLocalPreGain;

struct LocalTrackInfo {
    std::wstring title, artist, album;
    std::wstring fileType;
    int durationSeconds = 0;
    std::vector<uint8_t> artwork;
    std::vector<uint32_t> thumbnail;
    int64_t durationMs = 0;
};

struct LocalLibraryUpdate {
    enum class Kind { Scan, Track, RestoredTrack };
    Kind kind = Kind::Scan;
    unsigned revision = 0;
    std::wstring path;
    bool accessible = false;
    std::vector<std::wstring> folders;
    std::vector<std::wstring> files;
    LocalTrackInfo info;
    bool completeScan = false;
};

bool SameLocalPath(const std::wstring& first, const std::wstring& second);
bool IsLocalTrackMissing(const std::wstring& path);
void RequestLocalFolderScan(HWND window, unsigned revision, const std::wstring& folder,
    const std::wstring& restoreRoot = {}, const std::wstring& restoreTrack = {});
void RequestLocalTrackInfo(HWND window, unsigned revision, std::vector<std::wstring> files);
void StartLocalLoudnessCache();
void SetLocalLoudnessEnabled(bool enabled);
void RequestLocalLoudnessScan(const std::wstring& directory, std::vector<std::wstring> files);
void PrioritizeLocalLoudness(std::vector<std::wstring> files);
void RemoveLocalLoudnessTrack(const std::wstring& path);
std::vector<LocalLibraryUpdate> TakeLocalLibraryUpdates();
void ShutdownLocalLibrary();

struct LocalWaveform {
    int64_t durationMs = 0;
    std::vector<uint8_t> peaks;
};

void RequestLocalWaveform(HWND window, const std::wstring& path);
bool TakeLocalWaveform(LocalWaveform& waveform);

enum class LocalCoverStatus {
    Preview, Saved, MissingTags, NoImage, Busy, Changed, Unsupported, Failed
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
bool TakeLocalCoverTags(UINT_PTR token, LocalCoverFileInfo& info);
bool TakeLocalCoverResult(UINT_PTR token, LocalCoverResult& result);
void CancelLocalCover(UINT_PTR token);

struct LocalTrackQueue {
    std::wstring rootFolder;
    std::wstring folder;
    std::vector<std::wstring> files;
    int index = -1;
    bool removed = false;

    bool CanStep(int direction) const;
    const std::wstring* Current() const;
    void RefreshFromScan(const std::wstring& scannedFolder, const std::vector<std::wstring>& sortedFiles);
};

struct LocalTrackPreGain {
    // The local worker resolves this once; subsequent seeks reuse the same result.
    bool resolved = false;
    std::optional<double> gainDb;
};

struct LocalPlaybackUpdate {
    enum class Kind {
        Ready, Position, PreGain, OutputReconnecting, OutputRecovered, End, FileMissing, FileError, OutputError, SeekError
    };
    Kind kind;
    unsigned long generation;
    LocalTrackInfo info;
    int64_t positionMs = 0;
    std::optional<double> preGainDb;
};

struct LocalPlaybackStopPosition {
    unsigned long generation = 0;
    int64_t positionMs = 0;
};

// Effects are captured on the UI thread; volume and EQ are already atomic.
void UpdateLocalPlaybackEffects();
// Worker lifetime is owned by the main playback command thread.
void StartLocalPlaybackWorker(HWND window, std::wstring path, unsigned long generation,
    int64_t startMs, bool retainTrackInfo, std::shared_ptr<LocalTrackPreGain> preGain);
void CancelLocalPlaybackWorker();
LocalPlaybackStopPosition StopLocalPlaybackWorker(bool keepSpectrum = false);
std::vector<LocalPlaybackUpdate> TakeLocalPlaybackUpdates();
