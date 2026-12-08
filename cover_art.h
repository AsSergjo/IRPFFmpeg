#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

inline constexpr int kStationThumbnailSize = 64;
inline constexpr char kCurrentTrackCoverFile[] = "cover_cache\\cover.jpg";

enum class StationThumbnailKind { TrackCover, ConfiguredLogo, SearchedLogo };

struct StationThumbnailRequest {
    std::wstring source;
    StationThumbnailKind kind = StationThumbnailKind::TrackCover;

    bool operator==(const StationThumbnailRequest& other) const
    {
        return kind == other.kind && source == other.source;
    }
};

struct StationThumbnailResult {
    StationThumbnailRequest request;
    std::vector<uint32_t> pixels;
    bool freshPlaybackArtwork = false;
    bool retryable = false;
};

struct LocalArtworkImage {
    std::vector<uint8_t> jpeg;
    unsigned width = 0;
    unsigned height = 0;
};

struct LocalArtworkCandidates {
    std::vector<std::wstring> urls;
    std::size_t next = 0;

    bool HasMore() const { return next < urls.size(); }
};

enum class LocalArtworkSearch { TaggedVersion, OriginalVersion };

LocalArtworkCandidates FindLocalArtworkCandidates(const std::wstring& artist, const std::wstring& title,
    const std::wstring& album, const std::function<bool()>& wanted,
    LocalArtworkSearch search = LocalArtworkSearch::TaggedVersion);
LocalArtworkImage LoadNextLocalArtwork(LocalArtworkCandidates& candidates, const std::function<bool()>& wanted);

void StartCoverArtworkWorkers();
void StopCoverArtworkWorkers();
void QueueCoverLookup(const std::wstring& track, const std::wstring& stationUrl, unsigned long generation);
void QueueStationArtworkSearch(const std::wstring& stationName, const std::wstring& stationUrl, unsigned long generation);
std::string FindCachedStationArtwork(const std::wstring& stationUrl);
std::wstring FindCachedTrackArtwork(const std::wstring& trackName);
void SetStationThumbnailRequests(const std::vector<StationThumbnailRequest>& requests);
std::vector<StationThumbnailResult> TakeStationThumbnailResults();
void ApplyThumbnailCornerMask(std::vector<uint32_t>& pixels, int size);
void SaveCoverCacheIndex();
void SetClearCoverCacheOnExit(bool enabled);
bool IsClearCoverCacheOnExitEnabled();
void ClearCoverCacheNow();
