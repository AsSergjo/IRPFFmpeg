#define NOMINMAX
#include "local_play.h"
#include "IRPFFmpeg.h"
#include "audio_dsp.h"
#include "cover_art.h"
#include "eq_window.h"
#include "metadata_decode.h"

#include <SDL2/SDL_image.h>
#include <avrt.h>
#include <mmsystem.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <atomic>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <system_error>
#include <type_traits>
#include <unordered_map>

extern "C" {
#include <libavutil/crc.h>
}

#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

std::vector<std::wstring> g_localFolders;
std::wstring g_lastLocalFolder;

bool SameLocalPath(const std::wstring& first, const std::wstring& second)
{
    return CompareStringOrdinal(first.c_str(), -1, second.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool IsLocalTrackMissing(const std::wstring& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool SupportsLocalCoverEditing(const std::wstring& path)
{
    const auto ext = fs::path(path).extension().wstring();
    return _wcsicmp(ext.c_str(), L".mp3") == 0 || _wcsicmp(ext.c_str(), L".flac") == 0;
}

static auto LocalBrowseOrder(const std::wstring& folder)
{
    const size_t nameOffset = folder.size() + (folder.back() != L'\\' && folder.back() != L'/');
    return [nameOffset](const std::wstring& left, const std::wstring& right) {
        const int logical = StrCmpLogicalW(left.c_str() + nameOffset, right.c_str() + nameOffset);
        return logical != 0 ? logical < 0 : left < right;
    };
}

bool LocalTrackQueue::CanStep(int direction) const
{
    const auto next = static_cast<int64_t>(index) + direction;
    return !removed && index >= 0 && next >= 0 && next < static_cast<int64_t>(files.size());
}

const std::wstring* LocalTrackQueue::Current() const
{
    return index >= 0 && static_cast<size_t>(index) < files.size() ? &files[index] : nullptr;
}

void LocalTrackQueue::RefreshFromScan(const std::wstring& scannedFolder,
    const std::vector<std::wstring>& sortedFiles)
{
    const auto* current = Current();
    if (!current || removed || folder.empty() || !SameLocalPath(folder, scannedFolder)) return;

    auto updated = sortedFiles;
    auto position = std::find(updated.begin(), updated.end(), *current);
    if (position == updated.end()) {
        position = std::find_if(updated.begin(), updated.end(),
            [&](const auto& path) { return SameLocalPath(path, *current); });
    }
    if (position == updated.end()) {
        // The open file can still be playing even if it is no longer listed on disk.
        position = updated.insert(std::lower_bound(updated.begin(), updated.end(), *current,
            LocalBrowseOrder(folder)), *current);
    }
    index = static_cast<int>(position - updated.begin());
    files = std::move(updated);
}

static void ScanFolder(LocalLibraryUpdate& result, const std::wstring& restoreRoot,
    const std::atomic<uint64_t>& token, uint64_t revision)
{
    const auto& folder = result.path;
    if (folder.empty() || token.load() != revision) return;

    // A saved child can have been replaced by a link since it was last opened.
    if (!restoreRoot.empty()) {
        std::vector<fs::path> children;
        for (fs::path current(folder); !SameLocalPath(current.native(), restoreRoot);) {
            if (token.load() != revision) return;
            auto parent = current.parent_path();
            if (parent.empty() || parent == current) return;
            children.push_back(std::move(current));
            current = std::move(parent);
        }
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            if (token.load() != revision) return;
            const DWORD attributes = GetFileAttributesW(it->c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return;
        }
    }

    std::error_code error;
    fs::directory_iterator it(folder, error), end;
    if (error) return;
    result.accessible = true;
    bool complete = true;
    constexpr const wchar_t* formats[] = { L".mp3", L".flac", L".wav", L".m4a",
        L".aac", L".ogg", L".opus" };
    for (; it != end && !error; it.increment(error)) {
        if (token.load() != revision) return;
        const auto& entry = *it;
        std::error_code statusError;
        const auto status = entry.status(statusError);
        if (statusError) {
            complete = false;
            continue;
        }
        if (fs::is_directory(status)) {
            // Directory junctions and symlinks can lead outside the added folder.
            const DWORD attributes = GetFileAttributesW(entry.path().c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                result.folders.push_back(entry.path().wstring());
            }
        }
        else if (fs::is_regular_file(status)) {
            const auto extension = entry.path().extension().wstring();
            if (std::any_of(std::begin(formats), std::end(formats),
                [&](const wchar_t* value) { return _wcsicmp(extension.c_str(), value) == 0; })) {
                result.files.push_back(entry.path().wstring());
            }
        }
    }
    if (token.load() != revision) return;
    result.completeScan = complete && !error;

    const auto byName = LocalBrowseOrder(folder);
    std::sort(result.folders.begin(), result.folders.end(), byName);
    std::sort(result.files.begin(), result.files.end(), byName);
}

namespace {

struct InputFile {
    AVFormatContext* format = nullptr;
    AVCodecContext* decoder = nullptr;
    int stream = -1;
    ~InputFile()
    {
        avcodec_free_context(&decoder);
        avformat_close_input(&format);
    }

    bool Open(const std::wstring& path, AVIOInterruptCB interrupt, bool decode)
    {
        format = avformat_alloc_context();
        if (!format) return false;
        format->interrupt_callback = interrupt;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "protocol_whitelist", "file", 0);
        av_dict_set(&options, "format_whitelist", "mp3,flac,wav,mov,aac,ogg", 0);
        const auto name = wstring_to_utf8(path);
        const int opened = avformat_open_input(&format, name.c_str(), nullptr, &options);
        av_dict_free(&options);
        if (opened < 0 || avformat_find_stream_info(format, nullptr) < 0) return false;
        const AVCodec* codec = nullptr;
        stream = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
        if (stream < 0 || !codec) return false;
        if (!decode) return true;
        decoder = avcodec_alloc_context3(codec);
        if (!decoder || avcodec_parameters_to_context(decoder, format->streams[stream]->codecpar) < 0) return false;
        decoder->pkt_timebase = format->streams[stream]->time_base;
        return avcodec_open2(decoder, codec, nullptr) >= 0;
    }

    int64_t DurationMs() const
    {
        const auto* audio = format->streams[stream];
        if (audio->duration > 0) return av_rescale_q(audio->duration, audio->time_base, { 1, 1000 });
        return format->duration > 0 ? av_rescale(format->duration, 1000, AV_TIME_BASE) : 0;
    }

    int64_t StreamStart() const
    {
        const auto* audio = format->streams[stream];
        if (audio->start_time != AV_NOPTS_VALUE) return audio->start_time;
        return format->start_time == AV_NOPTS_VALUE ? 0 :
            av_rescale_q(format->start_time, { 1, AV_TIME_BASE }, audio->time_base);
    }

    bool Seek(int64_t startMs)
    {
        const auto base = format->streams[stream]->time_base;
        // Give compressed audio a short preroll before the first sample we actually play.
        const auto preroll = StreamStart() + av_rescale_q((std::max)(int64_t{}, startMs - 250), { 1, 1000 }, base);
        if (avformat_seek_file(format, stream, INT64_MIN, preroll, preroll, 0) < 0 &&
            av_seek_frame(format, stream, preroll, AVSEEK_FLAG_BACKWARD) < 0) return false;
        avcodec_flush_buffers(decoder);
        return true;
    }

    int64_t SamplesBefore(const AVFrame& frame, int64_t positionMs) const
    {
        if (frame.best_effort_timestamp == AV_NOPTS_VALUE || frame.sample_rate <= 0) return -1;
        const auto base = format->streams[stream]->time_base;
        const auto target = StreamStart() + av_rescale_q_rnd(positionMs, { 1, 1000 }, base, AV_ROUND_UP);
        const auto samples = av_rescale_q_rnd(target - frame.best_effort_timestamp, base,
            { 1, frame.sample_rate }, AV_ROUND_UP);
        return (std::max)(int64_t{}, samples);
    }

    std::wstring Tag(const char* key) const
    {
        const auto* entry = av_dict_get(format->streams[stream]->metadata, key, nullptr, 0);
        if (!entry || !*entry->value) entry = av_dict_get(format->metadata, key, nullptr, 0);
        return entry ? DecodeMetadataToWideString(entry->value) : std::wstring{};
    }

    LocalTrackInfo Info(const std::wstring& path) const
    {
        LocalTrackInfo info;
        const fs::path filename(path);
        const auto extension = filename.extension().wstring();
        if (extension.size() > 1) {
            info.fileType = extension.substr(1);
            CharUpperBuffW(info.fileType.data(), static_cast<DWORD>(info.fileType.size()));
        }
        info.title = Tag("title");
        if (info.title.empty()) info.title = filename.stem().wstring();
        info.artist = Tag("artist");
        info.album = Tag("album");
        info.durationMs = DurationMs();
        if (info.durationMs > 0) {
            info.durationSeconds = static_cast<int>((std::min)(
                av_rescale_rnd(info.durationMs, 1, 1000, AV_ROUND_UP),
                static_cast<int64_t>((std::numeric_limits<int>::max)())));
        }
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            const auto* picture = format->streams[i];
            const auto& packet = picture->attached_pic;
            if ((picture->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
                packet.data && packet.size > 0 && packet.size <= 16 * 1024 * 1024) {
                info.artwork.assign(packet.data, packet.data + packet.size);
                break;
            }
        }
        return info;
    }
};

std::vector<uint32_t> MakeThumbnail(const std::vector<uint8_t>& artwork)
{
    if (artwork.empty()) return {};
    std::unique_ptr<SDL_Surface, decltype(&SDL_FreeSurface)> source(
        IMG_Load_RW(SDL_RWFromConstMem(artwork.data(), static_cast<int>(artwork.size())), 1),
        SDL_FreeSurface);
    if (!source) return {};
    std::unique_ptr<SDL_Surface, decltype(&SDL_FreeSurface)> target(
        SDL_CreateRGBSurfaceWithFormat(0, kLocalThumbnailSize, kLocalThumbnailSize, 32,
            SDL_PIXELFORMAT_ARGB8888), SDL_FreeSurface);
    if (!target) return {};
    std::unique_ptr<SDL_Surface, decltype(&SDL_FreeSurface)> converted(
        SDL_ConvertSurfaceFormat(source.get(), SDL_PIXELFORMAT_ARGB8888, 0), SDL_FreeSurface);
    if (!converted) return {};
    SDL_SetSurfaceBlendMode(converted.get(), SDL_BLENDMODE_NONE);
    const int side = (std::min)(converted->w, converted->h);
    SDL_Rect crop = { (converted->w - side) / 2, (converted->h - side) / 2, side, side };
    if (SDL_BlitScaled(converted.get(), &crop, target.get(), nullptr) != 0) return {};
    std::vector<uint32_t> pixels(kLocalThumbnailSize * kLocalThumbnailSize);
    for (int y = 0; y < kLocalThumbnailSize; ++y) {
        memcpy(pixels.data() + y * kLocalThumbnailSize,
            static_cast<const uint8_t*>(target->pixels) + y * target->pitch,
            kLocalThumbnailSize * sizeof(uint32_t));
    }
    ApplyThumbnailCornerMask(pixels, kLocalThumbnailSize);
    return pixels;
}

struct CoverFileCloser {
    void operator()(void* handle) const { CloseHandle(handle); }
};
using CoverFile = std::unique_ptr<void, CoverFileCloser>;

CoverFile OpenCoverFile(const fs::path& path, DWORD access, DWORD share, DWORD mode)
{
    const HANDLE file = CreateFileW(path.c_str(), access, share, nullptr, mode,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    return CoverFile(file == INVALID_HANDLE_VALUE ? nullptr : file);
}

bool ReadCoverBytes(HANDLE file, void* data, DWORD size)
{
    DWORD read = 0;
    return !size || (ReadFile(file, data, size, &read, nullptr) && read == size);
}

bool WriteCoverBytes(HANDLE file, const void* data, DWORD size)
{
    DWORD written = 0;
    return !size || (WriteFile(file, data, size, &written, nullptr) && written == size);
}

bool SameCoverSource(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b)
{
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow &&
        a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
        CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
}

void AppendCoverNumber(std::vector<uint8_t>& data, uint32_t number, int bits = 8)
{
    for (int i = 3; i >= 0; --i) {
        data.push_back(static_cast<uint8_t>((number >> (i * bits)) & ((1u << bits) - 1)));
    }
}

uint32_t CoverNumber(const uint8_t* data, int bits)
{
    uint32_t result = 0;
    for (int i = 0; i < 4; ++i) result = (result << bits) | data[i];
    return result;
}

bool CopyCoverBytes(HANDLE input, HANDLE output, uint64_t size, const std::function<bool()>& wanted)
{
    std::array<uint8_t, 64 * 1024> buffer;
    while (size) {
        const auto chunk = static_cast<DWORD>((std::min)(size, static_cast<uint64_t>(buffer.size())));
        if (!wanted() || !ReadCoverBytes(input, buffer.data(), chunk) ||
            !WriteCoverBytes(output, buffer.data(), chunk)) return false;
        size -= chunk;
    }
    return true;
}

LocalCoverStatus WriteMp3Picture(HANDLE input, HANDLE output, uint64_t size, const LocalArtworkImage& image,
    const std::function<bool()>& wanted)
{
    uint8_t header[10]{};
    if (!ReadCoverBytes(input, header, sizeof(header))) return LocalCoverStatus::Failed;
    const bool hasId3 = std::memcmp(header, "ID3", 3) == 0;
    const int version = hasId3 ? header[3] : 3;
    constexpr uint8_t kTagUnsync = 0x80;
    constexpr uint8_t kFrameUnsync = 0x02;
    constexpr uint8_t kDataLength = 0x01;
    const bool tagUnsynced = version == 4 && header[5] == kTagUnsync;
    std::vector<uint8_t> oldTag;
    if (hasId3) {
        // v2.4 stores frame sizes after unsynchronization; v2.3 does not.
        if ((version != 3 && version != 4) || header[4] || (header[5] && !tagUnsynced) ||
            ((header[6] | header[7] | header[8] | header[9]) & 0x80)) return LocalCoverStatus::Unsupported;
        const uint32_t tagSize = CoverNumber(header + 6, 7);
        if (tagSize > 16 * 1024 * 1024 || tagSize + sizeof(header) >= size)
            return LocalCoverStatus::Unsupported;
        oldTag.resize(tagSize);
        if (!ReadCoverBytes(input, oldTag.data(), tagSize)) return LocalCoverStatus::Failed;
        size -= tagSize + sizeof(header);
        size_t offset = 0, kept = 0;
        while (offset < oldTag.size() && oldTag[offset] != 0) {
            if (oldTag.size() - offset < 10) return LocalCoverStatus::Unsupported;
            const auto* frame = oldTag.data() + offset;
            if (version == 4 && ((frame[4] | frame[5] | frame[6] | frame[7]) & 0x80))
                return LocalCoverStatus::Unsupported;
            const uint32_t frameSize = CoverNumber(frame + 4, version == 4 ? 7 : 8);
            if (frameSize > oldTag.size() - offset - 10) return LocalCoverStatus::Unsupported;
            bool front = false;
            if (std::memcmp(frame, "APIC", 4) == 0) {
                const int allowedFlags = version == 4 ? kFrameUnsync | kDataLength : 0;
                if (frame[9] & ~allowedFlags) return LocalCoverStatus::Unsupported;
                const size_t lengthBytes = (frame[9] & kDataLength) ? 4 : 0;
                if (frameSize < lengthBytes + 4) return LocalCoverStatus::Unsupported;
                const auto* picture = frame + 10 + lengthBytes;
                // The ASCII MIME type and the picture type precede any escaped bytes.
                const auto* end = frame + 10 + frameSize;
                const auto* mimeEnd = std::find(picture + 1, end, uint8_t{});
                if (end - mimeEnd < 2) return LocalCoverStatus::Unsupported;
                front = mimeEnd[1] == 3;
                if (front && (frame[8] & (version == 4 ? 0x10 : 0x20))) return LocalCoverStatus::Unsupported;
            }
            const size_t frameBytes = 10 + frameSize;
            if (!front) {
                if (kept != offset) std::memmove(oldTag.data() + kept, frame, frameBytes);
                kept += frameBytes;
            }
            offset += frameBytes;
        }
        if (std::any_of(oldTag.begin() + offset, oldTag.end(), [](uint8_t c) { return c != 0; }))
            return LocalCoverStatus::Unsupported;
        oldTag.resize(kept + oldTag.size() - offset);
        std::fill(oldTag.begin() + kept, oldTag.end(), uint8_t{});
    }
    else if (!SetFilePointerEx(input, {}, nullptr, FILE_BEGIN)) return LocalCoverStatus::Failed;

    constexpr char mime[] = "image/jpeg";
    std::vector<uint8_t> picture{ 0 }; // Text encoding.
    picture.reserve(image.jpeg.size() + sizeof(mime) + 3);
    picture.insert(picture.end(), std::begin(mime), std::end(mime));
    picture.insert(picture.end(), { 3, 0 }); // Front cover, empty description.
    const auto rawSize = picture.size() + image.jpeg.size();
    if (tagUnsynced) {
        for (size_t i = 0; i < image.jpeg.size(); ++i) {
            const auto byte = image.jpeg[i];
            picture.push_back(byte);
            if (byte == 0xff && (i + 1 == image.jpeg.size() ||
                image.jpeg[i + 1] == 0 || image.jpeg[i + 1] >= 0xe0)) picture.push_back(0);
        }
    }
    else {
        picture.insert(picture.end(), image.jpeg.begin(), image.jpeg.end());
    }
    const auto payloadSize = static_cast<uint32_t>(picture.size());
    std::vector<uint8_t> prefix{ 'I', 'D', '3', static_cast<uint8_t>(version), 0,
        tagUnsynced ? kTagUnsync : uint8_t{} };
    AppendCoverNumber(prefix, static_cast<uint32_t>(oldTag.size()) + 10 + payloadSize, 7);
    prefix.insert(prefix.end(), { 'A', 'P', 'I', 'C' });
    AppendCoverNumber(prefix, payloadSize, version == 4 ? 7 : 8);
    prefix.insert(prefix.end(), { 0, picture.size() != rawSize ? kFrameUnsync : uint8_t{} });
    return WriteCoverBytes(output, prefix.data(), static_cast<DWORD>(prefix.size())) &&
        WriteCoverBytes(output, picture.data(), payloadSize) &&
        WriteCoverBytes(output, oldTag.data(), static_cast<DWORD>(oldTag.size())) &&
        CopyCoverBytes(input, output, size, wanted) ? LocalCoverStatus::Saved : LocalCoverStatus::Failed;
}

LocalCoverStatus WriteFlacPicture(HANDLE input, HANDLE output, uint64_t size, const LocalArtworkImage& image,
    const std::function<bool()>& wanted)
{
    uint8_t streamInfo[42]{};
    if (size <= sizeof(streamInfo) || !ReadCoverBytes(input, streamInfo, sizeof(streamInfo)) ||
        std::memcmp(streamInfo, "fLaC", 4) != 0 || (streamInfo[4] & 0x7f) != 0 ||
        streamInfo[5] || streamInfo[6] || streamInfo[7] != 34) return LocalCoverStatus::Unsupported;
    size -= sizeof(streamInfo);
    bool last = (streamInfo[4] & 0x80) != 0;
    streamInfo[4] = 0;
    if (!WriteCoverBytes(output, streamInfo, sizeof(streamInfo))) return LocalCoverStatus::Failed;

    constexpr char mime[] = "image/jpeg";
    const auto length = static_cast<uint32_t>(32 + sizeof(mime) - 1 + image.jpeg.size());
    std::vector<uint8_t> picture;
    AppendCoverNumber(picture, 0x06000000u | length);
    AppendCoverNumber(picture, 3);
    AppendCoverNumber(picture, sizeof(mime) - 1);
    picture.insert(picture.end(), std::begin(mime), std::end(mime) - 1);
    AppendCoverNumber(picture, 0); // Description length.
    AppendCoverNumber(picture, image.width);
    AppendCoverNumber(picture, image.height);
    AppendCoverNumber(picture, 24);
    AppendCoverNumber(picture, 0); // Number of palette colors.
    AppendCoverNumber(picture, static_cast<uint32_t>(image.jpeg.size()));
    if (!WriteCoverBytes(output, picture.data(), static_cast<DWORD>(picture.size())) ||
        !WriteCoverBytes(output, image.jpeg.data(), static_cast<DWORD>(image.jpeg.size())))
        return LocalCoverStatus::Failed;

    // The last input block might be an old cover that we skip.
    LARGE_INTEGER lastWrittenBlock{};
    lastWrittenBlock.QuadPart = sizeof(streamInfo);
    uint8_t lastWrittenType = 6;
    while (!last) {
        uint8_t block[4]{};
        if (size < sizeof(block) || !wanted() || !ReadCoverBytes(input, block, sizeof(block)))
            return LocalCoverStatus::Failed;
        const auto type = static_cast<uint8_t>(block[0] & 0x7f);
        if (type == 0 || type == 127) return LocalCoverStatus::Unsupported;
        last = (block[0] & 0x80) != 0;
        block[0] = type;
        const auto blockLength = CoverNumber(block, 8) & 0x00ffffffu;
        size -= sizeof(block);
        if (blockLength > size) return LocalCoverStatus::Failed;
        uint8_t pictureType[4]{};
        const DWORD prefixSize = type == 6 ? sizeof(pictureType) : 0;
        if (blockLength < prefixSize || !ReadCoverBytes(input, pictureType, prefixSize))
            return LocalCoverStatus::Failed;
        const auto remaining = blockLength - prefixSize;
        if (type == 6 && CoverNumber(pictureType, 8) == 3) {
            LARGE_INTEGER skip{};
            skip.QuadPart = remaining;
            if (!SetFilePointerEx(input, skip, nullptr, FILE_CURRENT)) return LocalCoverStatus::Failed;
        }
        else {
            if (!SetFilePointerEx(output, {}, &lastWrittenBlock, FILE_CURRENT) ||
                !WriteCoverBytes(output, block, sizeof(block)) ||
                !WriteCoverBytes(output, pictureType, prefixSize) ||
                !CopyCoverBytes(input, output, remaining, wanted)) return LocalCoverStatus::Failed;
            lastWrittenType = type;
        }
        size -= blockLength;
    }
    lastWrittenType |= 0x80;
    return size && SetFilePointerEx(output, lastWrittenBlock, nullptr, FILE_BEGIN) &&
        WriteCoverBytes(output, &lastWrittenType, 1) && SetFilePointerEx(output, {}, nullptr, FILE_END) &&
        CopyCoverBytes(input, output, size, wanted) ? LocalCoverStatus::Saved : LocalCoverStatus::Failed;
}

void RebindLocalLoudnessAfterCoverSave(const std::wstring& path, const BY_HANDLE_FILE_INFORMATION& original,
    const BY_HANDLE_FILE_INFORMATION& saved);

LocalCoverResult SaveLocalTrackCover(const LocalCoverPreview& preview, const std::function<bool()>& wanted)
{
    if (!SupportsLocalCoverEditing(preview.path) || preview.image.jpeg.empty() ||
        preview.image.jpeg.size() > 2 * 1024 * 1024) return { LocalCoverStatus::Unsupported };
    const fs::path path(preview.path);
    const auto share = FILE_SHARE_READ | FILE_SHARE_DELETE;
    auto input = OpenCoverFile(path, GENERIC_READ, share, OPEN_EXISTING);
    if (!input) return { GetLastError() == ERROR_SHARING_VIOLATION ? LocalCoverStatus::Busy : LocalCoverStatus::Failed };
    BY_HANDLE_FILE_INFORMATION current{};
    if (!GetFileInformationByHandle(input.get(), &current) || !SameCoverSource(preview.source, current))
        return { LocalCoverStatus::Changed };
    if (current.nNumberOfLinks != 1 ||
        (current.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)))
        return { LocalCoverStatus::Unsupported };

    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, ARRAYSIZE(name))) return {};
    const auto temp = path.parent_path() / (std::wstring(L".irp-cover-") + name + L".tmp");
    auto backup = temp;
    backup += L".original";
    auto output = OpenCoverFile(temp, GENERIC_WRITE, 0, CREATE_NEW);
    if (!output) return {};

    const uint64_t size = (static_cast<uint64_t>(current.nFileSizeHigh) << 32) | current.nFileSizeLow;
    const bool mp3 = _wcsicmp(path.extension().c_str(), L".mp3") == 0;
    auto status = mp3 ? WriteMp3Picture(input.get(), output.get(), size, preview.image, wanted) :
        WriteFlacPicture(input.get(), output.get(), size, preview.image, wanted);
    if (status == LocalCoverStatus::Saved && !FlushFileBuffers(output.get())) status = LocalCoverStatus::Failed;
    output.reset();

    if (status == LocalCoverStatus::Saved) {
        InputFile check;
        if (!wanted() || !check.Open(temp.wstring(), {}, false) ||
            check.Info(temp.wstring()).artwork != preview.image.jpeg)
            status = LocalCoverStatus::Failed;
    }
    BY_HANDLE_FILE_INFORMATION staged{};
    bool stagedKnown = false;
    if (status == LocalCoverStatus::Saved) {
        const auto byPath = OpenCoverFile(path, FILE_READ_ATTRIBUTES, share, OPEN_EXISTING);
        if (!byPath || !GetFileInformationByHandle(byPath.get(), &current) || !SameCoverSource(preview.source, current))
            status = LocalCoverStatus::Changed;
        const auto prepared = OpenCoverFile(temp, FILE_READ_ATTRIBUTES, share, OPEN_EXISTING);
        stagedKnown = prepared && GetFileInformationByHandle(prepared.get(), &staged);
    }
    LocalCoverResult result{ status };
    if (status == LocalCoverStatus::Saved) {
        if (!wanted()) result.status = LocalCoverStatus::Failed;
        else if (ReplaceFileW(path.c_str(), temp.c_str(), backup.c_str(), 0, nullptr, nullptr)) {
            input.reset();
            if (stagedKnown) {
                const auto saved = OpenCoverFile(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, OPEN_EXISTING);
                BY_HANDLE_FILE_INFORMATION replaced{};
                if (saved && GetFileInformationByHandle(saved.get(), &replaced) && SameCoverSource(staged, replaced)) {
                    RebindLocalLoudnessAfterCoverSave(preview.path, current, replaced);
                }
            }
            if (!DeleteFileW(backup.c_str())) result.recoveryPath = backup.wstring();
            result.thumbnail = MakeThumbnail(preview.image.jpeg);
            return result;
        }
        else {
            const DWORD error = GetLastError();
            result.status = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION ?
                LocalCoverStatus::Busy : LocalCoverStatus::Failed;
            input.reset();
            if (GetFileAttributesW(backup.c_str()) != INVALID_FILE_ATTRIBUTES) {
                if (!MoveFileExW(backup.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH))
                    result.recoveryPath = backup.wstring();
            }
        }
    }
    DeleteFileW(temp.c_str());
    return result;
}

LocalCoverResult FindLocalCover(const std::wstring& path, const std::function<bool()>& wanted,
    const std::function<void(const LocalCoverFileInfo&)>& tagsReady)
{
    if (!SupportsLocalCoverEditing(path)) return { LocalCoverStatus::Unsupported };
    auto preview = std::make_shared<LocalCoverPreview>();
    preview->path = path;
    {
        const auto snapshot = OpenCoverFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            OPEN_EXISTING);
        if (!snapshot || !GetFileInformationByHandle(snapshot.get(), &preview->source)) return {};
        if (preview->source.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
            FILE_ATTRIBUTE_READONLY)) return { LocalCoverStatus::Unsupported };
        InputFile input;
        AVIOInterruptCB interrupt{ [](void* context) -> int {
            return !(*static_cast<const std::function<bool()>*>(context))();
        }, const_cast<std::function<bool()>*>(&wanted) };
        if (!input.Open(path, interrupt, false)) return {};
        const char* format = _wcsicmp(fs::path(path).extension().c_str(), L".mp3") == 0 ? "mp3" : "flac";
        if (std::strcmp(input.format->iformat->name, format) != 0) return { LocalCoverStatus::Unsupported };
        const auto tag = [&](const char* name) -> std::wstring {
            auto value = input.Tag(name);
            const auto first = value.find_first_not_of(L" \t\r\n");
            if (first == std::wstring::npos) return {};
            return value.substr(first, value.find_last_not_of(L" \t\r\n") - first + 1);
        };
        preview->artist = tag("artist");
        preview->title = tag("title");
        preview->album = tag("album");
        BY_HANDLE_FILE_INFORMATION after{};
        if (!GetFileInformationByHandle(snapshot.get(), &after) || !SameCoverSource(preview->source, after))
            return { LocalCoverStatus::Changed };
    }
    if (!wanted()) return {};
    tagsReady(*preview);
    if (preview->artist.empty() || preview->title.empty()) return { LocalCoverStatus::MissingTags };
    auto candidates = FindLocalArtworkCandidates(preview->artist, preview->title, preview->album, wanted);
    preview->image = LoadNextLocalArtwork(candidates, wanted);
    if (preview->image.jpeg.empty() && wanted()) {
        auto alternatives = FindLocalArtworkCandidates(preview->artist, preview->title, preview->album, wanted,
            LocalArtworkSearch::OriginalVersion);
        auto& urls = alternatives.urls;
        urls.erase(std::remove_if(urls.begin(), urls.end(), [&](const auto& url) {
            return std::find(candidates.urls.begin(), candidates.urls.end(), url) != candidates.urls.end();
        }), urls.end());
        preview->image = LoadNextLocalArtwork(alternatives, wanted);
        candidates = std::move(alternatives);
    }
    if (preview->image.jpeg.empty()) return { LocalCoverStatus::NoImage };
    LocalCoverResult result{ LocalCoverStatus::Preview, std::move(preview) };
    result.candidates = std::move(candidates);
    return result;
}

struct LocalCoverJob {
    HWND window;
    UINT_PTR token;
    LocalCoverRequest request;
};

std::mutex coverJobMutex;
std::condition_variable coverJobWake;
std::optional<LocalCoverJob> pendingCoverJob;
std::optional<LocalCoverFileInfo> readyCoverTags;
std::optional<LocalCoverResult> readyCoverResult;
std::thread coverJobThread;
std::atomic<UINT_PTR> coverJobToken{ 0 };
bool coverJobsClosing = false;

void LocalCoverLoop()
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        LocalCoverJob job{};
        {
            std::unique_lock lock(coverJobMutex);
            coverJobWake.wait(lock, [] { return coverJobsClosing || pendingCoverJob; });
            if (coverJobsClosing) break;
            job = std::move(*pendingCoverJob);
            pendingCoverJob.reset();
        }
        const std::function<bool()> wanted = [&] { return coverJobToken.load() == job.token; };
        LocalCoverResult result;
        if (wanted() && SUCCEEDED(com)) {
            auto& request = job.request;
            if (request.operation == LocalCoverOperation::Find) {
                result = FindLocalCover(request.path, wanted, [&](const LocalCoverFileInfo& info) {
                    {
                        std::lock_guard lock(coverJobMutex);
                        if (!wanted()) return;
                        readyCoverTags = info;
                    }
                    PostMessageW(job.window, WM_APP_LOCAL_COVER_TAGS, job.token, 0);
                });
            }
            else if (request.operation == LocalCoverOperation::Save && request.selection) {
                result = SaveLocalTrackCover(*request.selection, wanted);
            }
            else if (request.operation == LocalCoverOperation::Next && request.selection) {
                auto image = LoadNextLocalArtwork(request.candidates, wanted);
                result.candidates = std::move(request.candidates);
                result.status = LocalCoverStatus::NoImage;
                if (!image.jpeg.empty()) {
                    auto preview = std::make_shared<LocalCoverPreview>();
                    static_cast<LocalCoverFileInfo&>(*preview) = *request.selection;
                    preview->image = std::move(image);
                    result.status = LocalCoverStatus::Preview;
                    result.preview = std::move(preview);
                }
            }
        }
        {
            std::lock_guard lock(coverJobMutex);
            if (!wanted()) continue;
            readyCoverResult = std::move(result);
        }
        PostMessageW(job.window, WM_APP_LOCAL_COVER, job.token, 0);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

struct LibraryRequest {
    HWND window;
    unsigned revision;
    uint64_t token;
    std::wstring folder;
    std::vector<std::wstring> files;
    std::wstring restoreRoot;
    std::wstring restoreTrack;
};

std::mutex libraryMutex;
std::condition_variable libraryWake;
std::atomic<uint64_t> scanToken{ 0 };
std::optional<LibraryRequest> scanRequest, probeRequest;
std::vector<LocalLibraryUpdate> libraryUpdates;
std::thread libraryThread;
bool libraryClosing = false;

void PostLibraryResult(const LibraryRequest& request, LocalLibraryUpdate result)
{
    {
        std::lock_guard lock(libraryMutex);
        if (libraryClosing || scanToken.load() != request.token) return;
        libraryUpdates.push_back(std::move(result));
    }
    PostMessageW(request.window, WM_APP_LOCAL_LIBRARY, 0, 0);
}

void LibraryLoop()
{
    for (;;) {
        LibraryRequest request{};
        bool scan;
        {
            std::unique_lock lock(libraryMutex);
            libraryWake.wait(lock, [] { return libraryClosing || scanRequest || probeRequest; });
            if (libraryClosing) return;
            scan = scanRequest.has_value();
            auto& pending = scan ? scanRequest : probeRequest;
            request = std::move(*pending);
            pending.reset();
        }
        const auto probe = [&](const std::wstring& path, LocalLibraryUpdate::Kind kind) {
            LocalLibraryUpdate result{ kind, request.revision };
            result.path = path;
            InputFile input;
            AVIOInterruptCB interrupt{ [](void* opaque) -> int {
                return scanToken.load() != static_cast<LibraryRequest*>(opaque)->token;
            }, &request };
            result.accessible = input.Open(path, interrupt, false);
            if (result.accessible) {
                result.info = input.Info(path);
                result.info.thumbnail = MakeThumbnail(result.info.artwork);
                if (kind != LocalLibraryUpdate::Kind::RestoredTrack) result.info.artwork = std::vector<uint8_t>{};
            }
            PostLibraryResult(request, std::move(result));
        };
        if (scan) {
            LocalLibraryUpdate result{ LocalLibraryUpdate::Kind::Scan, request.revision };
            result.path = request.folder;
            ScanFolder(result, request.restoreRoot, scanToken, request.token);
            std::wstring restoredPath;
            if (result.accessible && !request.restoreTrack.empty()) {
                const auto found = std::find_if(result.files.begin(), result.files.end(),
                    [&](const auto& path) { return SameLocalPath(path, request.restoreTrack); });
                if (found != result.files.end()) restoredPath = *found;
            }
            PostLibraryResult(request, std::move(result));
            if (!restoredPath.empty() && scanToken.load() == request.token) {
                probe(restoredPath, LocalLibraryUpdate::Kind::RestoredTrack);
            }
        }
        else {
            for (const auto& path : request.files) {
                if (scanToken.load() != request.token) break;
                probe(path, LocalLibraryUpdate::Kind::Track);
            }
        }
    }
}

std::mutex playbackUpdatesMutex;
std::vector<LocalPlaybackUpdate> playbackUpdates;
std::atomic_bool localCancel{ false };
std::thread localThread;
// Written by the worker and consumed by the playback controller after join.
LocalPlaybackStopPosition localStopPosition;
// Only the audio worker and its controller after joining the worker access this.
bool localSpectrumActive = false;
std::atomic<unsigned> effects{ 0 };

void PostLocalUpdate(HWND window, LocalPlaybackUpdate update)
{
    {
        std::lock_guard lock(playbackUpdatesMutex);
        if (localCancel.load()) return;
        playbackUpdates.push_back(std::move(update));
    }
    PostMessageW(window, WM_APP_LOCAL_PLAYBACK, 0, 0);
}

struct AudioOutput {
    // WASAPI converts this stereo float stream to the shared endpoint's mix format.
    static constexpr int Rate = 48000;
    static constexpr int Channels = 2;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    UINT32 capacity = 0;
    bool started = false;
    HRESULT failure = S_OK;

    ~AudioOutput()
    {
        if (started) client->Stop();
        render.Reset();
        client.Reset();
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (SUCCEEDED(com)) CoUninitialize();
    }

    bool Check(HRESULT result)
    {
        if (SUCCEEDED(result)) return true;
        failure = result;
        return false;
    }

    bool Open()
    {
        if (!Check(com)) return false;
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> endpoint;
        if (!Check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(enumerator.GetAddressOf()))) ||
            !Check(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, endpoint.GetAddressOf())) ||
            !Check(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(client.GetAddressOf())))) return false;
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = Channels;
        format.nSamplesPerSec = Rate;
        format.wBitsPerSample = sizeof(float) * 8;
        format.nBlockAlign = Channels * sizeof(float);
        format.nAvgBytesPerSec = Rate * format.nBlockAlign;
        if (!Check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                1000000, 0, &format, nullptr)) ||
            !Check(client->GetBufferSize(&capacity)) || !capacity ||
            !Check(client->GetService(IID_PPV_ARGS(render.GetAddressOf())))) return false;
        ResetRealtimeAudioDspState();
        ResetLimiterGainRider();
        if (g_hMainWnd && !localCancel.load()) {
            ClearShowCQTAudioBuffer();
            InitShowCQT();
            localSpectrumActive = true;
        }
        return true;
    }

    int64_t StopPositionMs(int64_t submitted, int64_t elapsed)
    {
        if (!started) return 0;
        if (FAILED(client->Stop())) return elapsed;
        started = false;
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding)) || padding > capacity) return elapsed;
        return av_rescale_rnd((std::max)(int64_t{}, submitted - padding), 1000, Rate, AV_ROUND_DOWN);
    }

    bool Write(const float* audio, int frames, int64_t& submitted, int64_t& elapsed)
    {
        while (frames > 0 && !localCancel.load()) {
            UINT32 padding = 0;
            if (!Check(client->GetCurrentPadding(&padding)) || padding > capacity) return false;
            elapsed = av_rescale_rnd((std::max)(int64_t{}, submitted - padding), 1000, Rate, AV_ROUND_DOWN);
            const UINT32 count = (std::min)(capacity - padding, static_cast<UINT32>(frames));
            if (!count) {
                Sleep(3);
                continue;
            }
            BYTE* data = nullptr;
            if (!Check(render->GetBuffer(count, &data))) return false;
            memcpy(data, audio, count * Channels * sizeof(float));
            if (!Check(render->ReleaseBuffer(count, 0))) return false;
            if (!started) {
                if (!Check(client->Start())) return false;
                started = true;
            }
            ProcessAudioForShowCQT(audio, count, Rate, Channels);
            submitted += count;
            frames -= count;
            audio += count * Channels;
        }
        return !localCancel.load();
    }

    template<class Report>
    bool Drain(int64_t submitted, Report report)
    {
        while (!localCancel.load()) {
            UINT32 padding = 0;
            if (!Check(client->GetCurrentPadding(&padding)) || padding > capacity) return false;
            report(av_rescale_rnd((std::max)(int64_t{}, submitted - padding), 1000, Rate, AV_ROUND_DOWN));
            if (!padding) return true;
            Sleep(3);
        }
        return false;
    }
};

struct LocalAudio {
    const unsigned long generation;
    const std::optional<float> preGainScale;
    const bool preGainEnabled;
    AudioOutput output;
    SwrContext* swr = nullptr;
    AVChannelLayout inputLayout{};
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    int inputRate = 0;
    int inputFormat = AV_SAMPLE_FMT_NONE;
    AVFilterGraph* graph = nullptr;
    AVFilterContext *source = nullptr, *sink = nullptr;
    AVFrame* filterFrame = av_frame_alloc();
    AVFrame* filtered = av_frame_alloc();
    std::vector<float> samples;
    int64_t submitted = 0;
    unsigned loadedEffects = 0;
    float volume = -1.0f;
    float gains[kParametricEqBandCount]{}, qs[kParametricEqBandCount]{};
    bool first = true;
    bool outputFailed = false;

    ~LocalAudio()
    {
        swr_free(&swr);
        av_channel_layout_uninit(&inputLayout);
        av_frame_free(&filterFrame);
        av_frame_free(&filtered);
        avfilter_graph_free(&graph);
    }

    bool OpenFilters()
    {
        graph = avfilter_graph_alloc();
        return graph && filterFrame && filtered &&
            init_audio_filter_graph(graph, AV_SAMPLE_FMT_FLTP, output.Rate, AV_CH_LAYOUT_STEREO,
                current_volume.load(), &source, nullptr, nullptr, &sink) >= 0;
    }

    bool ApplyEffects(int count)
    {
        if (!count) return true;
        constexpr int channels = AudioOutput::Channels;
        const int rate = output.Rate;
        auto* data = samples.data();
        if (localCancel.load()) return false;
        loadedEffects = effects.load();
        if (preGainScale) {
            const float scale = *preGainScale;
            for (int i = 0; i < count * channels; ++i) data[i] *= scale;
        }
        const bool useLufs = (loadedEffects & 1) != 0 && (!preGainEnabled || kAllowLocalLufsWithPreGain);
        if (useLufs) AnalyzeLufsGainNormalizer(data, count, channels, rate);
        RemoveDCOffset(data, count, channels, rate);
        if (useLufs) ApplyLufsGainNormalizer(data, count, channels, rate, generation);
        if (loadedEffects & 2) ProcessSpeechIntelligibilityCompressor(data, count, channels, rate);

        const auto command = [&](const char* target, const char* name, float value) {
            char argument[32];
            snprintf(argument, sizeof(argument), "%.4f", value);
            return avfilter_graph_send_command(graph, target, name, argument, nullptr, 0, 0) >= 0;
        };
        const float newVolume = current_volume.load();
        if (volume != newVolume) {
            if (!command("postVol", "volume", newVolume)) return false;
            volume = newVolume;
        }
        for (int i = 0; i < kParametricEqBandCount; ++i) {
            char target[16];
            snprintf(target, sizeof(target), "peq%d", i);
            const float gain = g_parametricEqGainDb[i].load();
            const float q = g_parametricEqQ[i].load();
            if ((first || gain != gains[i]) && !command(target, "g", gain)) return false;
            if ((first || q != qs[i]) && !command(target, "w", q)) return false;
            gains[i] = gain;
            qs[i] = q;
        }
        first = false;

        filterFrame->format = AV_SAMPLE_FMT_FLTP;
        filterFrame->sample_rate = rate;
        filterFrame->nb_samples = count;
        filterFrame->ch_layout = stereo;
        filterFrame->pts = submitted;
        if (av_frame_get_buffer(filterFrame, 0) < 0) return false;
        for (int ch = 0; ch < channels; ++ch) {
            auto* plane = reinterpret_cast<float*>(filterFrame->extended_data[ch]);
            for (int i = 0; i < count; ++i) plane[i] = data[i * channels + ch];
        }
        const int pushed = av_buffersrc_add_frame(source, filterFrame);
        av_frame_unref(filterFrame);
        if (pushed < 0 || av_buffersink_get_samples(sink, filtered, count) < 0 ||
            filtered->format != AV_SAMPLE_FMT_FLTP || filtered->nb_samples != count) return false;
        for (int ch = 0; ch < channels; ++ch) {
            const auto* plane = reinterpret_cast<const float*>(filtered->extended_data[ch]);
            for (int i = 0; i < count; ++i) data[i * channels + ch] = plane[i];
        }
        av_frame_unref(filtered);

        if (loadedEffects & 4) ProcessDeepBass(data, count, channels, rate, 0.2f);
        if (loadedEffects & 8) ProcessStereoWidth(data, count, channels, 1.0f + (loadedEffects >> 8) / 100.0f);
        if (loadedEffects & 16) ProcessExciter(data, count, channels, rate, 0.55f);
        const int total = count * channels;
        if (loadedEffects & 32) ApplyLimiterGainRider(data, total);
        else ResetLimiterGainRider(false);
        const auto activity = ApplyFinalLimiter(data, total, 0.97f);
        if (loadedEffects & 32) UpdateLimiterGainRider(activity, total, count, rate);
        return true;
    }

    bool Process(int count, int64_t& elapsed)
    {
        return ApplyEffects(count) && output.Write(samples.data(), count, submitted, elapsed);
    }

    bool Flush(int64_t& elapsed)
    {
        if (!swr) return true;
        while (!localCancel.load()) {
            constexpr int chunk = 4096;
            samples.resize(chunk * output.Channels);
            uint8_t* destination[] = { reinterpret_cast<uint8_t*>(samples.data()) };
            const int count = swr_convert(swr, destination, chunk, nullptr, 0);
            if (count <= 0) return count == 0;
            if (!Process(count, elapsed)) {
                outputFailed = true;
                return false;
            }
        }
        return false;
    }

    bool Convert(const AVFrame& frame, int64_t& elapsed, int skipSamples)
    {
        if (frame.sample_rate <= 0 || frame.nb_samples <= 0 ||
            frame.ch_layout.nb_channels <= 0 || frame.ch_layout.nb_channels > 64) return false;
        AVChannelLayout layout{};
        if (frame.ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            av_channel_layout_default(&layout, frame.ch_layout.nb_channels);
        }
        else if (av_channel_layout_copy(&layout, &frame.ch_layout) < 0) return false;
        if (!swr || inputRate != frame.sample_rate || inputFormat != frame.format ||
            av_channel_layout_compare(&inputLayout, &layout) != 0) {
            if (!Flush(elapsed)) {
                av_channel_layout_uninit(&layout);
                return false;
            }
            swr_free(&swr);
            av_channel_layout_uninit(&inputLayout);
            inputLayout = layout;
            layout = {};
            inputRate = frame.sample_rate;
            inputFormat = frame.format;
            if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLT, output.Rate,
                    &inputLayout, static_cast<AVSampleFormat>(inputFormat), inputRate, 0, nullptr) < 0 ||
                swr_init(swr) < 0) return false;
        }
        av_channel_layout_uninit(&layout);
        const int remaining = frame.nb_samples - skipSamples;
        const int capacity = swr_get_out_samples(swr, remaining);
        if (capacity <= 0 || capacity > output.Rate * 4) return false;
        samples.resize(static_cast<size_t>(capacity) * output.Channels);
        uint8_t* destination[] = { reinterpret_cast<uint8_t*>(samples.data()) };
        const auto format = static_cast<AVSampleFormat>(frame.format);
        const bool planar = av_sample_fmt_is_planar(format) != 0;
        const int channels = frame.ch_layout.nb_channels;
        const int stride = av_get_bytes_per_sample(format) * (planar ? 1 : channels);
        std::array<const uint8_t*, 64> input{};
        for (int plane = 0; plane < (planar ? channels : 1); ++plane) {
            input[plane] = frame.extended_data[plane] + static_cast<size_t>(skipSamples) * stride;
        }
        const int count = swr_convert(swr, destination, capacity, input.data(), remaining);
        if (count < 0) return false;
        if (!Process(count, elapsed)) {
            outputFailed = true;
            return false;
        }
        return true;
    }
};

template<class Canceled, class Consume>
bool DecodeLocalAudio(InputFile& file, Canceled canceled, Consume consume, bool skipInvalidPackets = true)
{
    const auto freePacket = [](AVPacket* packet) { av_packet_free(&packet); };
    const auto freeFrame = [](AVFrame* frame) { av_frame_free(&frame); };
    std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
    std::unique_ptr<AVFrame, decltype(freeFrame)> frame(av_frame_alloc(), freeFrame);
    if (!packet || !frame) return false;
    bool rejectedMp3Tail = false;

    const auto decode = [&](AVPacket* input) {
        const int sent = avcodec_send_packet(file.decoder, input);
        if (input && sent == AVERROR_INVALIDDATA) {
            if (skipInvalidPackets) return true;
            if (file.decoder->codec_id == AV_CODEC_ID_MP3) {
                // In the loudness scan, accept this only if no other audio packet follows.
                rejectedMp3Tail = true;
                return true;
            }
        }
        if (sent < 0) return false;
        while (!canceled()) {
            const int result = avcodec_receive_frame(file.decoder, frame.get());
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return true;
            if (result < 0 || !consume(*frame)) return false;
            av_frame_unref(frame.get());
        }
        return false;
    };

    while (!canceled()) {
        const int read = av_read_frame(file.format, packet.get());
        if (read == AVERROR_EOF) return decode(nullptr);
        if (read < 0) break;
        const bool ok = packet->stream_index != file.stream || (!rejectedMp3Tail && decode(packet.get()));
        av_packet_unref(packet.get());
        if (!ok) break;
    }
    return false;
}

struct LocalFileStamp {
    uint64_t size, modified, created;

    bool operator==(const LocalFileStamp& other) const {
        return size == other.size && modified == other.modified && created == other.created;
    }
};

LocalFileStamp MakeLocalFileStamp(DWORD sizeHigh, DWORD sizeLow, FILETIME modified, FILETIME created)
{
    const auto join = [](DWORD high, DWORD low) { return (static_cast<uint64_t>(high) << 32) | low; };
    return { join(sizeHigh, sizeLow), join(modified.dwHighDateTime, modified.dwLowDateTime),
        join(created.dwHighDateTime, created.dwLowDateTime) };
}

std::optional<LocalFileStamp> ReadLocalFileStamp(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return std::nullopt;
    return MakeLocalFileStamp(info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime, info.ftCreationTime);
}

struct LoudnessJobs {
    std::vector<std::wstring> files;
    size_t index = 0;
    bool Pending() const { return index < files.size(); }
};

struct LocalPreGainResult {
    LocalFileStamp stamp;
    double gainDb;
};

struct LocalLoudnessFolder {
    std::unordered_map<std::wstring, std::optional<LocalPreGainResult>> gains;
    LoudnessJobs jobs;
};

struct LoudnessFolderOrder {
    bool operator()(const std::wstring& left, const std::wstring& right) const {
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

// Keep visited folders in memory; the queue contains only folders with unfinished scans.
using LoudnessFolders = std::map<std::wstring, LocalLoudnessFolder, LoudnessFolderOrder>;
LoudnessFolders loudnessFolders;
std::deque<LocalLoudnessFolder*> loudnessPendingFolders;
std::mutex loudnessMutex;
std::condition_variable loudnessWake;
std::atomic<uint64_t> loudnessRevision{ 0 };
LoudnessJobs loudnessPriority;
std::thread loudnessThread;
bool loudnessEnabled = false;
bool loudnessClosing = false;

fs::path loudnessCachePath;
std::atomic_bool loudnessCacheLoading{ false };
bool loudnessCacheDirty = false;
std::vector<std::wstring> loudnessCacheRemovals;
struct LocalStampRebind {
    std::wstring path;
    LocalFileStamp before, after;
};
std::vector<LocalStampRebind> loudnessCacheRebinds;

fs::path LocalLoudnessFolderKey(const fs::path& directory)
{
    auto key = directory.lexically_normal().make_preferred();
    if (!key.has_filename() && key.has_relative_path()) key = key.parent_path();
    return key;
}

constexpr char kLocalFcMagic[] = { 'I', 'R', 'P', 'L', 'F', 'C', 0x0D, 0x0A };
constexpr uint32_t kLocalFcFormat = 1;
// Bump this when the measurement pipeline changes, even if its target stays the same.
constexpr uint32_t kLocalFcMeasurement = 1;
constexpr std::array<uint32_t, 6> kLocalFcIdentity = { kLocalFcFormat, kLocalFcMeasurement,
    static_cast<uint32_t>(static_cast<int>(kLoudnessTargetLufs * 100)),
    static_cast<uint32_t>(static_cast<int>(kLoudnessMinGainDb * 10)),
    static_cast<uint32_t>(static_cast<int>(kLoudnessMaxGainDb * 10)), AudioOutput::Rate };
constexpr size_t kLocalFcHeaderSize = sizeof(kLocalFcMagic) + (kLocalFcIdentity.size() + 2) * sizeof(uint32_t);
constexpr size_t kLocalFcMaxBytes = 16 * 1024 * 1024;
constexpr uint32_t kLocalFcMaxFolders = 4096;
constexpr uint32_t kLocalFcMaxTracks = 200000;
constexpr size_t kLocalFcMinTrackBytes = sizeof(uint32_t) + 1 + 3 * sizeof(uint64_t) + sizeof(uint16_t);
constexpr size_t kLocalFcMaxPathBytes = kLocalMaxPathChars * 3;

template<typename UInt>
void StoreLocalFcNumber(std::vector<uint8_t>& data, size_t offset, UInt value)
{
    static_assert(std::is_unsigned_v<UInt>);
    for (size_t i = 0; i < sizeof(UInt); ++i) data[offset + i] = static_cast<uint8_t>(value >> (8 * i));
}

template<typename UInt>
void AppendLocalFcNumber(std::vector<uint8_t>& data, UInt value)
{
    const auto offset = data.size();
    data.resize(offset + sizeof(UInt));
    StoreLocalFcNumber(data, offset, value);
}

struct LocalFcReader {
    const std::vector<uint8_t>& data;
    size_t offset = sizeof(kLocalFcMagic);

    size_t Remaining() const { return data.size() - offset; }

    template<typename UInt>
    bool Read(UInt& result)
    {
        static_assert(std::is_unsigned_v<UInt>);
        if (Remaining() < sizeof(UInt)) return false;
        uint64_t value = 0;
        for (size_t i = 0; i < sizeof(UInt); ++i) value |= static_cast<uint64_t>(data[offset++]) << (8 * i);
        result = static_cast<UInt>(value);
        return true;
    }

    bool Path(std::wstring& result)
    {
        uint32_t size = 0;
        if (!Read(size) || !size || size > kLocalFcMaxPathBytes || size > Remaining()) return false;
        const auto* bytes = reinterpret_cast<const char*>(data.data() + offset);
        if (memchr(bytes, 0, size)) return false;
        const int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, size, nullptr, 0);
        if (chars <= 0 || static_cast<size_t>(chars) > kLocalMaxPathChars) return false;
        result.resize(chars);
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, size, result.data(), chars) != chars) return false;
        offset += size;
        return true;
    }
};

bool AppendLocalFcPath(std::vector<uint8_t>& data, const std::wstring& path)
{
    if (path.empty() || path.size() > kLocalMaxPathChars || path.find(L'\0') != std::wstring::npos) return false;
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(),
        static_cast<int>(path.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0 || data.size() + sizeof(uint32_t) + size > kLocalFcMaxBytes) return false;
    AppendLocalFcNumber(data, static_cast<uint32_t>(size));
    const auto offset = data.size();
    data.resize(offset + size);
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()),
        reinterpret_cast<char*>(data.data() + offset), size, nullptr, nullptr) == size;
}

uint32_t LocalFcChecksum(const uint8_t* payload, size_t size)
{
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), 0, payload, size);
}

LoudnessFolders ReadLocalFc(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto size = file.tellg();
    if (size < static_cast<std::streamoff>(kLocalFcHeaderSize + sizeof(uint32_t)) ||
        size > static_cast<std::streamoff>(kLocalFcMaxBytes)) return {};

    std::vector<uint8_t> data(static_cast<size_t>(size));
    if (!file.seekg(0) || !file.read(reinterpret_cast<char*>(data.data()), data.size()) ||
        memcmp(data.data(), kLocalFcMagic, sizeof(kLocalFcMagic)) != 0) return {};
    LocalFcReader reader{ data };
    for (const auto expected : kLocalFcIdentity) {
        uint32_t value = 0;
        if (!reader.Read(value) || value != expected) return {};
    }
    uint32_t payloadSize = 0, checksum = 0, folderCount = 0;
    if (!reader.Read(payloadSize) || !reader.Read(checksum) || payloadSize != reader.Remaining() ||
        checksum != LocalFcChecksum(data.data() + reader.offset, payloadSize) ||
        !reader.Read(folderCount) || folderCount > kLocalFcMaxFolders) return {};

    LoudnessFolders restored;
    uint32_t trackCount = 0;
    for (uint32_t i = 0; i < folderCount; ++i) {
        std::wstring directory;
        uint32_t entries = 0;
        if (!reader.Path(directory) || !reader.Read(entries) || !entries ||
            entries > kLocalFcMaxTracks - trackCount || entries > reader.Remaining() / kLocalFcMinTrackBytes ||
            !fs::path(directory).is_absolute() || LocalLoudnessFolderKey(directory).native() != directory) return {};
        auto [folder, inserted] = restored.try_emplace(std::move(directory));
        if (!inserted) return {};
        auto& gains = folder->second.gains;
        gains.reserve(entries);
        trackCount += entries;
        for (uint32_t j = 0; j < entries; ++j) {
            std::wstring name;
            LocalFileStamp stamp{};
            uint16_t encoded = 0;
            if (!reader.Path(name) || name == L"." || name == L".." ||
                name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos ||
                !reader.Read(stamp.size) || !reader.Read(stamp.modified) || !reader.Read(stamp.created) ||
                !reader.Read(encoded)) return {};
            const int tenths = encoded < 0x8000 ? encoded : static_cast<int>(encoded) - 0x10000;
            if (tenths < kLoudnessMinGainDb * 10 || tenths > kLoudnessMaxGainDb * 10 ||
                !gains.try_emplace(std::move(name), LocalPreGainResult{ stamp, tenths / 10.0 }).second) return {};
        }
    }
    if (reader.Remaining()) return {};
    return restored;
}

bool SaveLocalFc(const fs::path& path, const LoudnessFolders& folders)
{
    std::vector<uint8_t> data(std::begin(kLocalFcMagic), std::end(kLocalFcMagic));
    for (auto value : kLocalFcIdentity) AppendLocalFcNumber(data, value);
    AppendLocalFcNumber(data, uint32_t{}); // Payload size
    AppendLocalFcNumber(data, uint32_t{}); // Checksum
    AppendLocalFcNumber(data, uint32_t{}); // Number of folders
    uint32_t folderCount = 0, trackCount = 0;
    for (const auto& [directory, folder] : folders) {
        const auto count = std::count_if(folder.gains.begin(), folder.gains.end(),
            [](const auto& file) { return file.second.has_value(); });
        if (!count) continue;
        if (folderCount >= kLocalFcMaxFolders || count > kLocalFcMaxTracks - trackCount ||
            !AppendLocalFcPath(data, directory)) return false;
        ++folderCount;
        trackCount += static_cast<uint32_t>(count);
        AppendLocalFcNumber(data, static_cast<uint32_t>(count));
        for (const auto& [name, result] : folder.gains) {
            if (!result) continue;
            if (!AppendLocalFcPath(data, name) ||
                data.size() + 3 * sizeof(uint64_t) + sizeof(uint16_t) > kLocalFcMaxBytes) return false;
            AppendLocalFcNumber(data, result->stamp.size);
            AppendLocalFcNumber(data, result->stamp.modified);
            AppendLocalFcNumber(data, result->stamp.created);
            AppendLocalFcNumber(data, static_cast<uint16_t>(std::lround(result->gainDb * 10)));
        }
    }
    StoreLocalFcNumber(data, kLocalFcHeaderSize, folderCount);
    const auto payloadSize = static_cast<uint32_t>(data.size() - kLocalFcHeaderSize);
    StoreLocalFcNumber(data, kLocalFcHeaderSize - 2 * sizeof(uint32_t), payloadSize);
    StoreLocalFcNumber(data, kLocalFcHeaderSize - sizeof(uint32_t),
        LocalFcChecksum(data.data() + kLocalFcHeaderSize, payloadSize));

    auto temp = path;
    temp += L".tmp";
    DeleteFileW(temp.c_str());
    const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool saved = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
        written == data.size() && FlushFileBuffers(file);
    const bool closed = CloseHandle(file) != FALSE;
    if (saved && closed && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    DeleteFileW(temp.c_str());
    return false;
}

// These entries are owned by the folder cache; callers hold loudnessMutex.
std::optional<LocalPreGainResult>* FindLocalPreGainEntry(const fs::path& path,
    LoudnessFolders& folders = loudnessFolders)
{
    const auto folder = folders.find(LocalLoudnessFolderKey(path.parent_path()).native());
    if (folder == folders.end()) return nullptr;
    const auto file = folder->second.gains.find(path.filename().native());
    return file == folder->second.gains.end() ? nullptr : &file->second;
}

std::optional<double> FindLocalPreGain(const std::wstring& path, const LocalFileStamp& stamp)
{
    if (loudnessCacheLoading.load()) return std::nullopt;
    std::lock_guard lock(loudnessMutex);
    const auto* entry = FindLocalPreGainEntry(path);
    if (!entry || !*entry || !((*entry)->stamp == stamp)) return std::nullopt;
    return (*entry)->gainDb;
}

void ApplyLocalStampRebind(const std::wstring& path, const LocalFileStamp& before, const LocalFileStamp& after)
{
    auto* entry = FindLocalPreGainEntry(path);
    if (!entry || !*entry || !((*entry)->stamp == before)) return;
    (*entry)->stamp = after;
    loudnessCacheDirty = true;
    // An in-flight scan of the old version must not overwrite the rebound entry.
    ++loudnessRevision;
}

void PublishLocalFc(LoudnessFolders restored)
{
    std::lock_guard lock(loudnessMutex);
    for (const auto& path : loudnessCacheRemovals) {
        if (auto* saved = FindLocalPreGainEntry(path, restored); saved && *saved) {
            saved->reset();
            loudnessCacheDirty = true;
        }
    }
    loudnessCacheRemovals.clear();

    loudnessFolders.merge(restored);
    // A folder already scanned in this session owns its membership, not the disk snapshot.
    for (auto& [directory, folder] : restored) {
        auto& current = loudnessFolders.find(directory)->second.gains;
        for (auto& [name, result] : folder.gains) {
            if (!result) continue;
            if (const auto found = current.find(name); found != current.end()) {
                if (!found->second) found->second = result;
            }
            else loudnessCacheDirty = true;
        }
    }
    for (const auto& change : loudnessCacheRebinds) {
        ApplyLocalStampRebind(change.path, change.before, change.after);
    }
    loudnessCacheRebinds.clear();
    loudnessCacheLoading.store(false);
}

void RebindLocalLoudnessAfterCoverSave(const std::wstring& path, const BY_HANDLE_FILE_INFORMATION& original,
    const BY_HANDLE_FILE_INFORMATION& saved)
{
    const auto before = MakeLocalFileStamp(original.nFileSizeHigh, original.nFileSizeLow,
        original.ftLastWriteTime, original.ftCreationTime);
    const auto after = MakeLocalFileStamp(saved.nFileSizeHigh, saved.nFileSizeLow,
        saved.ftLastWriteTime, saved.ftCreationTime);
    if (before == after) return;
    std::lock_guard lock(loudnessMutex);
    if (loudnessCacheLoading.load()) loudnessCacheRebinds.push_back({ path, before, after });
    else ApplyLocalStampRebind(path, before, after);
}

std::optional<double> MeasureLocalPreGain(const std::wstring& path, uint64_t revision)
{
    const auto canceled = [&] { return loudnessRevision.load() != revision; };
    AVIOInterruptCB interrupt{ [](void* opaque) -> int {
        return loudnessRevision.load() != *static_cast<const uint64_t*>(opaque);
    }, &revision };
    InputFile input;
    if (!input.Open(path, interrupt, true) || canceled()) return std::nullopt;

    const auto freeGraph = [](AVFilterGraph* graph) { avfilter_graph_free(&graph); };
    const auto freeFrame = [](AVFrame* frame) { av_frame_free(&frame); };
    std::unique_ptr<AVFilterGraph, decltype(freeGraph)> graph(avfilter_graph_alloc(), freeGraph);
    std::unique_ptr<AVFrame, decltype(freeFrame)> output(av_frame_alloc(), freeFrame);
    if (!graph || !output) return std::nullopt;
    graph->nb_threads = 1;
    AVFilterContext *source = nullptr, *format = nullptr, *meter = nullptr, *sink = nullptr;
    int inputRate = 0, inputFormat = AV_SAMPLE_FMT_NONE;
    int64_t samples = 0;

    const auto openGraph = [&](const AVFrame& frame) {
        const auto* abuffer = avfilter_get_by_name("abuffer");
        if (!abuffer) return false;
        source = avfilter_graph_alloc_filter(graph.get(), abuffer, "input");
        auto* params = av_buffersrc_parameters_alloc();
        if (!source || !params) {
            av_free(params);
            return false;
        }
        params->time_base = { 1, frame.sample_rate };
        params->sample_rate = frame.sample_rate;
        params->format = frame.format;
        const bool configured = av_channel_layout_copy(&params->ch_layout, &frame.ch_layout) >= 0 &&
            av_buffersrc_parameters_set(source, params) >= 0;
        av_channel_layout_uninit(&params->ch_layout);
        av_free(params);
        if (!configured || avfilter_init_str(source, nullptr) < 0) return false;

        char formatOptions[96]{};
        snprintf(formatOptions, sizeof(formatOptions), "sample_fmts=dbl:sample_rates=%d:channel_layouts=stereo",
            AudioOutput::Rate);
        const auto make = [&](AVFilterContext** ctx, const char* type, const char* name, const char* args) {
            const auto* filter = avfilter_get_by_name(type);
            return filter && avfilter_graph_create_filter(ctx, filter, name, args, nullptr, graph.get()) >= 0;
        };
        if (!make(&format, "aformat", "format", formatOptions) ||
            !make(&meter, "ebur128", "meter", "framelog=quiet") ||
            !make(&sink, "abuffersink", "output", nullptr) ||
            avfilter_link(source, 0, format, 0) < 0 || avfilter_link(format, 0, meter, 0) < 0 ||
            avfilter_link(meter, 0, sink, 0) < 0 || avfilter_graph_config(graph.get(), nullptr) < 0) return false;
        inputRate = frame.sample_rate;
        inputFormat = frame.format;
        return true;
    };

    const auto drain = [&] {
        while (!canceled()) {
            const int result = av_buffersink_get_frame(sink, output.get());
            if (result < 0) return result;
            av_frame_unref(output.get());
        }
        return AVERROR_EXIT;
    };
    const bool decoded = DecodeLocalAudio(input, canceled, [&](AVFrame& frame) {
        if (frame.sample_rate <= 0 || frame.nb_samples <= 0 ||
            frame.ch_layout.nb_channels <= 0 || frame.ch_layout.nb_channels > 64) return false;
        if (frame.ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            av_channel_layout_default(&frame.ch_layout, frame.ch_layout.nb_channels);
        }
        if (!source && !openGraph(frame)) return false;
        if (frame.sample_rate != inputRate || frame.format != inputFormat) return false;
        frame.pts = samples;
        samples += frame.nb_samples;
        return av_buffersrc_add_frame_flags(source, &frame, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0 &&
            drain() == AVERROR(EAGAIN);
    }, false);
    if (!decoded || !source || canceled() || samples * 5 < static_cast<int64_t>(inputRate) * 2 ||
        av_buffersrc_add_frame(source, nullptr) < 0 || drain() != AVERROR_EOF) return std::nullopt;

    double integrated = 0.0;
    if (av_opt_get_double(meter, "integrated", AV_OPT_SEARCH_CHILDREN, &integrated) < 0 ||
        !std::isfinite(integrated) || integrated <= -70.0 || integrated > 24.0) return std::nullopt;

    const double gain = std::clamp(kLoudnessTargetLufs - integrated,
        static_cast<double>(kLoudnessMinGainDb), static_cast<double>(kLoudnessMaxGainDb));
    return std::round(gain * 10.0) / 10.0;
}

void LocalLoudnessLoop()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (loudnessCacheLoading.load()) {
        LoudnessFolders restored;
        try {
            restored = ReadLocalFc(loudnessCachePath);
        }
        catch (const std::exception&) {
            // The cache is disposable; a read or allocation failure must not stop analysis.
        }
        PublishLocalFc(std::move(restored));
    }
    for (;;) {
        std::wstring path;
        uint64_t revision = 0;
        LoudnessJobs* jobs = nullptr;
        {
            std::unique_lock lock(loudnessMutex);
            loudnessWake.wait(lock, [] {
                return loudnessClosing || (loudnessEnabled &&
                    (loudnessPriority.Pending() || !loudnessPendingFolders.empty()));
            });
            if (loudnessClosing) break;
            jobs = loudnessPriority.Pending() ? &loudnessPriority : &loudnessPendingFolders.front()->jobs;
            path = jobs->files[jobs->index];
            revision = loudnessRevision.load();
        }
        const auto stamp = ReadLocalFileStamp(path);
        bool needsMeasurement = false;
        if (stamp) {
            std::lock_guard lock(loudnessMutex);
            if (loudnessRevision.load() != revision) continue;
            if (auto* entry = FindLocalPreGainEntry(path)) {
                if (*entry && !((*entry)->stamp == *stamp)) {
                    entry->reset();
                    loudnessCacheDirty = true;
                }
                needsMeasurement = !*entry;
            }
        }
        std::optional<double> measured;
        if (needsMeasurement && loudnessRevision.load() == revision) {
            measured = MeasureLocalPreGain(path, revision);
            if (measured && !(ReadLocalFileStamp(path) == stamp)) measured.reset();
        }
        std::lock_guard lock(loudnessMutex);
        if (loudnessRevision.load() != revision) continue;
        ++jobs->index;
        if (auto* entry = FindLocalPreGainEntry(path)) {
            if (measured) {
                *entry = LocalPreGainResult{ *stamp, *measured };
                loudnessCacheDirty = true;
            }
        }
        if (!jobs->Pending() && jobs != &loudnessPriority) {
            loudnessPendingFolders.pop_front();
            *jobs = {};
        }
    }
}

// Called with loudnessMutex held after changing the scan schedule.
void WakeLocalLoudnessWorker()
{
    if (!loudnessCacheLoading.load() &&
        (!loudnessEnabled || (!loudnessPriority.Pending() && loudnessPendingFolders.empty()))) return;
    if (!loudnessThread.joinable()) {
        try {
            loudnessThread = std::thread(LocalLoudnessLoop);
        }
        catch (const std::system_error&) {
            return;
        }
    }
    loudnessWake.notify_one();
}

struct WaveformRequest {
    HWND window;
    uint64_t token;
    std::wstring path;
};

std::mutex waveformMutex;
std::condition_variable waveformWake;
std::atomic<uint64_t> waveformToken{ 0 };
std::optional<WaveformRequest> waveformRequest;
std::optional<LocalWaveform> waveformResult;
std::thread waveformThread;
bool waveformClosing = false;

template<class T>
float SamplePeak(const uint8_t* samples, size_t count, double center, double scale)
{
    const auto* data = reinterpret_cast<const T*>(samples);
    double peak = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double magnitude = std::abs(static_cast<double>(data[i]) - center);
        if (magnitude > peak) peak = magnitude;
    }
    return static_cast<float>((std::min)(1.0, peak * scale));
}

float FramePeak(const AVFrame& frame, int offset, int count)
{
    const auto format = static_cast<AVSampleFormat>(frame.format);
    const bool planar = av_sample_fmt_is_planar(format) != 0;
    const int stride = planar ? 1 : frame.ch_layout.nb_channels;
    const auto packed = av_get_packed_sample_fmt(format);
    const int sampleBytes = av_get_bytes_per_sample(packed);
    float peak = 0.0f;
    for (int plane = 0; plane < (planar ? frame.ch_layout.nb_channels : 1); ++plane) {
        const auto* data = frame.extended_data[plane] + static_cast<size_t>(offset) * stride * sampleBytes;
        const auto n = static_cast<size_t>(count) * stride;
        float value = 0.0f;
        switch (packed) {
        case AV_SAMPLE_FMT_U8: value = SamplePeak<uint8_t>(data, n, 128.0, 1.0 / 128.0); break;
        case AV_SAMPLE_FMT_S16: value = SamplePeak<int16_t>(data, n, 0.0, 1.0 / 32768.0); break;
        case AV_SAMPLE_FMT_S32: value = SamplePeak<int32_t>(data, n, 0.0, 1.0 / 2147483648.0); break;
        case AV_SAMPLE_FMT_S64: value = SamplePeak<int64_t>(data, n, 0.0, 1.0 / 9223372036854775808.0); break;
        case AV_SAMPLE_FMT_FLT: value = SamplePeak<float>(data, n, 0.0, 1.0); break;
        case AV_SAMPLE_FMT_DBL: value = SamplePeak<double>(data, n, 0.0, 1.0); break;
        default: break;
        }
        peak = (std::max)(peak, value);
    }
    return peak;
}

LocalWaveform BuildWaveform(WaveformRequest& request)
{
    InputFile input;
    const auto canceled = [&] { return waveformToken.load() != request.token; };
    AVIOInterruptCB interrupt{ [](void* opaque) -> int {
        return waveformToken.load() != static_cast<const WaveformRequest*>(opaque)->token;
    }, &request };
    if (!input.Open(request.path, interrupt, true) || canceled()) return {};

    constexpr size_t maxBins = 2048;
    std::vector<uint8_t> peaks;
    peaks.reserve(maxBins);
    int64_t binUs = (std::max)(int64_t{ 1000 }, av_rescale(input.DurationMs(), 1000, 1024));
    int64_t elapsedUs = 0;
    const bool decoded = DecodeLocalAudio(input, canceled, [&](const AVFrame& frame) {
        const int rate = frame.sample_rate;
        if (rate <= 0 || frame.nb_samples <= 0 || frame.ch_layout.nb_channels <= 0 ||
            av_get_bytes_per_sample(static_cast<AVSampleFormat>(frame.format)) == 0) return false;
        const int64_t frameStart = elapsedUs;
        for (int offset = 0; offset < frame.nb_samples && !canceled();) {
            const auto time = frameStart + av_rescale_rnd(offset, AV_TIME_BASE, rate, AV_ROUND_DOWN);
            // Merge adjacent buckets if the file outlasts its reported duration.
            while (time / binUs >= static_cast<int64_t>(maxBins)) {
                for (size_t i = 0; i < peaks.size() / 2; ++i) {
                    peaks[i] = (std::max)(peaks[2 * i], peaks[2 * i + 1]);
                }
                if (peaks.size() % 2) peaks[peaks.size() / 2] = peaks.back();
                peaks.resize((peaks.size() + 1) / 2);
                binUs *= 2;
            }
            const auto bin = static_cast<size_t>(time / binUs);
            const auto end = av_rescale_rnd((bin + 1) * binUs - frameStart, rate, AV_TIME_BASE, AV_ROUND_UP);
            const int count = static_cast<int>(std::clamp(end - offset, int64_t{ 1 },
                static_cast<int64_t>(frame.nb_samples - offset)));
            if (bin >= peaks.size()) peaks.resize(bin + 1);
            const auto value = static_cast<uint8_t>(std::lround(255.0f * FramePeak(frame, offset, count)));
            peaks[bin] = (std::max)(peaks[bin], value);
            offset += count;
        }
        elapsedUs = av_add_stable({ 1, AV_TIME_BASE }, frameStart, { 1, rate }, frame.nb_samples);
        return !canceled();
    });
    if (!decoded || peaks.empty()) return {};

    // Fit quiet tracks to the seek display without letting one transient set the scale.
    constexpr int kDisplayTarget = 192;
    constexpr int kMinReferencePeak = 32;
    std::array<size_t, 256> histogram{};
    for (const auto peak : peaks) ++histogram[peak];
    const size_t audible = peaks.size() - histogram[0];
    if (audible > 0) {
        size_t rank = audible - audible / 20;
        int reference = 1;
        for (; reference < 255 && rank > histogram[reference]; ++reference) rank -= histogram[reference];
        reference = (std::max)(reference, kMinReferencePeak);
        if (reference < kDisplayTarget) {
            for (auto& peak : peaks) {
                peak = static_cast<uint8_t>((std::min)(255, (peak * kDisplayTarget + reference / 2) / reference));
            }
        }
    }
    return { (std::max)(int64_t{ 1 }, av_rescale(elapsedUs, 1, 1000)), std::move(peaks) };
}

void WaveformLoop()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    struct Cached {
        std::wstring path;
        WIN32_FILE_ATTRIBUTE_DATA stamp;
        LocalWaveform waveform;
    };
    std::deque<Cached> cache;
    const auto sameFile = [](const WIN32_FILE_ATTRIBUTE_DATA& a, const WIN32_FILE_ATTRIBUTE_DATA& b) {
        return a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
            CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
    };
    for (;;) {
        WaveformRequest request{};
        {
            std::unique_lock lock(waveformMutex);
            waveformWake.wait(lock, [] { return waveformClosing || waveformRequest.has_value(); });
            if (waveformClosing) return;
            request = std::move(*waveformRequest);
            waveformRequest.reset();
        }
        LocalWaveform waveform;
        WIN32_FILE_ATTRIBUTE_DATA stamp{};
        if (GetFileAttributesExW(request.path.c_str(), GetFileExInfoStandard, &stamp)) {
            const auto hit = std::find_if(cache.begin(), cache.end(), [&](const Cached& entry) {
                return SameLocalPath(entry.path, request.path) && sameFile(entry.stamp, stamp);
            });
            if (hit != cache.end()) {
                waveform = hit->waveform;
                Cached recent = std::move(*hit);
                cache.erase(hit);
                cache.push_front(std::move(recent));
            }
            else {
                waveform = BuildWaveform(request);
                WIN32_FILE_ATTRIBUTE_DATA current{};
                if (!GetFileAttributesExW(request.path.c_str(), GetFileExInfoStandard, &current) ||
                    !sameFile(stamp, current)) waveform = {};
                if (!waveform.peaks.empty() && waveformToken.load() == request.token) {
                    if (cache.size() >= 24) cache.pop_back();
                    cache.push_front({ request.path, stamp, waveform });
                }
            }
        }
        {
            std::lock_guard lock(waveformMutex);
            if (waveformClosing || waveformToken.load() != request.token) continue;
            waveformResult = std::move(waveform);
        }
        PostMessageW(request.window, WM_APP_LOCAL_WAVEFORM, 0, 0);
    }
}

struct LocalPlaybackAttempt {
    LocalPlaybackUpdate::Kind kind;
    HRESULT wasapiError = S_OK;
    bool openingOutput = false;
};

LocalPlaybackAttempt PlayFile(HWND window, const std::wstring& path, unsigned long generation,
    int64_t startMs, bool& trackInfoReady, bool& restoringOutput, const std::shared_ptr<LocalTrackPreGain>& preGain)
{
    using Kind = LocalPlaybackUpdate::Kind;
    localStopPosition = { generation, startMs };
    const auto canceled = [] { return localCancel.load(); };
    const auto stamp = preGain && !preGain->resolved ? ReadLocalFileStamp(path) : std::nullopt;
    InputFile file;
    AVIOInterruptCB interrupt{ [](void*) -> int { return localCancel.load(); }, nullptr };
    if (!file.Open(path, interrupt, true) || canceled()) {
        if (!canceled() && IsLocalTrackMissing(path)) return { Kind::FileMissing };
        return { startMs > 0 ? Kind::SeekError : Kind::FileError };
    }
    if (startMs > 0 && !file.Seek(startMs)) return { Kind::SeekError };
    const AVRational ms{ 1, 1000 };
    const auto base = file.format->streams[file.stream]->time_base;
    const auto origin = file.StreamStart();
    bool trim = startMs > 0;
    if (preGain && !preGain->resolved) {
        if (stamp && ReadLocalFileStamp(path) == stamp) {
            preGain->gainDb = FindLocalPreGain(path, *stamp);
        }
        preGain->resolved = true;
    }
    const auto gainDb = preGain ? preGain->gainDb : std::nullopt;
    const auto scale = gainDb
        ? std::optional<float>(static_cast<float>(std::pow(10.0, *gainDb / 20.0))) : std::nullopt;
    LocalAudio audio{ generation, scale, preGain != nullptr };
    if (!audio.OpenFilters()) return { Kind::OutputError };
    if (!audio.output.Open()) return { Kind::OutputError, audio.output.failure, true };
    if (preGain) PostLocalUpdate(window, { Kind::PreGain, generation, {}, 0, gainDb });
    const auto reportTrackInfo = [&] {
        if (trackInfoReady) return;
        PostLocalUpdate(window, { Kind::Ready, generation, file.Info(path) });
        trackInfoReady = true;
    };
    if (!trim) reportTrackInfo();

    int64_t elapsed = 0, offsetMs = startMs, lastReported = -100;
    const auto report = [&](int64_t played) {
        if (restoringOutput) {
            restoringOutput = false;
            PostLocalUpdate(window, { Kind::OutputRecovered, generation });
        }
        if (played - lastReported >= 100) {
            lastReported = played;
            PostLocalUpdate(window, { Kind::Position, generation, {}, offsetMs + played });
        }
    };
    const bool decoded = DecodeLocalAudio(file, canceled, [&](const AVFrame& frame) {
        int skip = 0;
        if (trim) {
            const auto missing = file.SamplesBefore(frame, startMs);
            if (missing < 0) return false;
            const AVRational sample{ 1, frame.sample_rate };
            if (missing >= frame.nb_samples) return true;
            skip = static_cast<int>(missing);
            const auto actualMs = av_rescale_q(frame.best_effort_timestamp - origin, base, ms) +
                av_rescale_q(skip, sample, ms);
            offsetMs = (std::max)(startMs, actualMs);
            trim = false;
            reportTrackInfo();
        }
        if (!audio.Convert(frame, elapsed, skip)) return false;
        if (audio.submitted) report(elapsed);
        return true;
    });
    Kind result;
    if (!decoded || !audio.Flush(elapsed) || !audio.submitted) {
        result = audio.outputFailed ? Kind::OutputError :
            (startMs > 0 && !audio.submitted ? Kind::SeekError : Kind::FileError);
    }
    else {
        result = audio.output.Drain(audio.submitted, [&](int64_t played) {
            elapsed = played;
            report(played);
        }) ? Kind::End : Kind::OutputError;
    }
    if (audio.output.started) {
        // After invalidation the old buffer is gone; resume from the last successful padding sample.
        localStopPosition.positionMs = offsetMs + (FAILED(audio.output.failure)
            ? elapsed : audio.output.StopPositionMs(audio.submitted, elapsed));
    }
    return { result, audio.output.failure };
}

} // namespace

void RequestLocalFolderScan(HWND window, unsigned revision, const std::wstring& folder,
    const std::wstring& restoreRoot, const std::wstring& restoreTrack)
{
    std::lock_guard lock(libraryMutex);
    if (libraryClosing) return;
    const auto token = ++scanToken;
    probeRequest.reset();
    scanRequest.reset();
    libraryUpdates.clear();
    if (!folder.empty()) scanRequest = LibraryRequest{ window, revision, token, folder, {}, restoreRoot, restoreTrack };
    if (!libraryThread.joinable() && scanRequest) libraryThread = std::thread(LibraryLoop);
    libraryWake.notify_one();
}

void RequestLocalTrackInfo(HWND window, unsigned revision, std::vector<std::wstring> files)
{
    if (files.empty()) return;
    std::lock_guard lock(libraryMutex);
    if (libraryClosing || !libraryThread.joinable()) return;
    probeRequest = LibraryRequest{ window, revision, scanToken.load(), {}, std::move(files), {} };
    libraryWake.notify_one();
}

void StartLocalLoudnessCache()
{
    std::error_code error;
    const auto path = fs::absolute(L"local_fc.dat", error);
    if (error) return;
    std::lock_guard lock(loudnessMutex);
    if (loudnessClosing || loudnessThread.joinable()) return;
    loudnessCachePath = path;
    loudnessCacheLoading.store(true);
    WakeLocalLoudnessWorker();
}

void SetLocalLoudnessEnabled(bool enabled)
{
    std::lock_guard lock(loudnessMutex);
    if (loudnessClosing || loudnessEnabled == enabled) return;
    loudnessEnabled = enabled;
    if (!enabled) loudnessPriority = {};
    ++loudnessRevision;
    WakeLocalLoudnessWorker();
}

void RequestLocalLoudnessScan(const std::wstring& directory, std::vector<std::wstring> files)
{
    const auto key = LocalLoudnessFolderKey(directory);
    std::lock_guard lock(loudnessMutex);
    if (loudnessClosing) return;
    auto& folder = loudnessFolders[key.native()];
    decltype(folder.gains) next;
    next.reserve(files.size());
    for (const auto& path : files) {
        const auto name = fs::path(path).filename();
        const auto previous = folder.gains.find(name.native());
        next.try_emplace(name.native(), previous == folder.gains.end() ? std::nullopt : previous->second);
    }
    if (!loudnessCacheDirty) {
        loudnessCacheDirty = std::any_of(folder.gains.begin(), folder.gains.end(), [&](const auto& file) {
            return file.second && next.find(file.first) == next.end();
        });
    }
    folder.gains.swap(next);

    auto& pending = loudnessPendingFolders;
    pending.erase(std::remove(pending.begin(), pending.end(), &folder), pending.end());
    folder.jobs = { std::move(files) };
    if (folder.jobs.Pending()) pending.push_front(&folder);
    ++loudnessRevision;
    WakeLocalLoudnessWorker();
}

void PrioritizeLocalLoudness(std::vector<std::wstring> files)
{
    std::lock_guard lock(loudnessMutex);
    if (loudnessClosing || !loudnessEnabled) return;
    files.erase(std::remove_if(files.begin(), files.end(), [](const auto& path) {
        return !FindLocalPreGainEntry(path);
    }), files.end());
    if (loudnessPriority.files == files && (files.empty() || loudnessPriority.Pending())) return;
    loudnessPriority = { std::move(files) };
    ++loudnessRevision;
    WakeLocalLoudnessWorker();
}

void RemoveLocalLoudnessTrack(const std::wstring& path)
{
    const fs::path file(path);
    std::lock_guard lock(loudnessMutex);
    if (loudnessCacheLoading.load()) loudnessCacheRemovals.push_back(path);
    const auto folder = loudnessFolders.find(LocalLoudnessFolderKey(file.parent_path()).native());
    if (folder != loudnessFolders.end()) {
        const auto found = folder->second.gains.find(file.filename().native());
        if (found != folder->second.gains.end()) {
            if (found->second) loudnessCacheDirty = true;
            folder->second.gains.erase(found);
        }
    }
}

std::vector<LocalLibraryUpdate> TakeLocalLibraryUpdates()
{
    std::lock_guard lock(libraryMutex);
    std::vector<LocalLibraryUpdate> result;
    result.swap(libraryUpdates);
    return result;
}

void RequestLocalWaveform(HWND window, const std::wstring& path)
{
    std::lock_guard lock(waveformMutex);
    if (waveformClosing) return;
    const auto token = ++waveformToken;
    waveformRequest.reset();
    waveformResult.reset();
    if (path.empty()) return;
    waveformRequest = WaveformRequest{ window, token, path };
    if (!waveformThread.joinable()) waveformThread = std::thread(WaveformLoop);
    waveformWake.notify_one();
}

bool TakeLocalWaveform(LocalWaveform& waveform)
{
    std::lock_guard lock(waveformMutex);
    if (!waveformResult) return false;
    waveform = std::move(*waveformResult);
    waveformResult.reset();
    return true;
}

UINT_PTR RequestLocalCover(HWND dialog, LocalCoverRequest request)
{
    std::lock_guard lock(coverJobMutex);
    if (coverJobsClosing) return 0;
    const UINT_PTR token = ++coverJobToken;
    readyCoverTags.reset();
    readyCoverResult.reset();
    pendingCoverJob = LocalCoverJob{ dialog, token, std::move(request) };
    if (!coverJobThread.joinable()) coverJobThread = std::thread(LocalCoverLoop);
    coverJobWake.notify_one();
    return token;
}

bool TakeLocalCoverTags(UINT_PTR token, LocalCoverFileInfo& info)
{
    std::lock_guard lock(coverJobMutex);
    if (coverJobToken.load() != token || !readyCoverTags) return false;
    info = std::move(*readyCoverTags);
    readyCoverTags.reset();
    return true;
}

bool TakeLocalCoverResult(UINT_PTR token, LocalCoverResult& result)
{
    std::lock_guard lock(coverJobMutex);
    if (coverJobToken.load() != token || !readyCoverResult) return false;
    result = std::move(*readyCoverResult);
    readyCoverResult.reset();
    return true;
}

void CancelLocalCover(UINT_PTR token)
{
    std::lock_guard lock(coverJobMutex);
    if (coverJobToken.load() != token) return;
    ++coverJobToken;
    pendingCoverJob.reset();
    readyCoverTags.reset();
    readyCoverResult.reset();
}

void ShutdownLocalLibrary()
{
    {
        std::lock_guard lock(loudnessMutex);
        loudnessClosing = true;
        ++loudnessRevision;
    }
    loudnessWake.notify_one();
    {
        std::lock_guard lock(libraryMutex);
        libraryClosing = true;
        ++scanToken;
        libraryUpdates.clear();
    }
    libraryWake.notify_one();
    {
        std::lock_guard lock(coverJobMutex);
        coverJobsClosing = true;
        ++coverJobToken;
        pendingCoverJob.reset();
        readyCoverTags.reset();
        readyCoverResult.reset();
    }
    coverJobWake.notify_one();
    {
        std::lock_guard lock(waveformMutex);
        waveformClosing = true;
        ++waveformToken;
        waveformRequest.reset();
        waveformResult.reset();
    }
    waveformWake.notify_one();
    if (libraryThread.joinable()) libraryThread.join();
    if (coverJobThread.joinable()) coverJobThread.join();
    if (waveformThread.joinable()) waveformThread.join();
    if (loudnessThread.joinable()) loudnessThread.join();
    if (loudnessCacheDirty && !loudnessCachePath.empty()) {
        try {
            if (SaveLocalFc(loudnessCachePath, loudnessFolders)) loudnessCacheDirty = false;
        }
        catch (const std::exception&) {
            // Keep the existing snapshot if the new one cannot be written.
        }
    }
}

void UpdateLocalPlaybackEffects()
{
    effects.store((g_enableLufsGainNormalizer ? 1u : 0u) |
        (g_enableSpeechIntelligibilityCompressor ? 2u : 0u) | (g_enableDeepBass ? 4u : 0u) |
        (g_enableStereoWidth ? 8u : 0u) | (g_enableExciter ? 16u : 0u) |
        (g_enableLimiterGainRider ? 32u : 0u) |
        (static_cast<unsigned>(std::clamp(g_stereoWidthPercent, 0, 100)) << 8));
}

void StartLocalPlaybackWorker(HWND window, std::wstring path, unsigned long generation,
    int64_t startMs, bool retainTrackInfo, std::shared_ptr<LocalTrackPreGain> preGain)
{
    localCancel.store(false);
    localThread = std::thread([window, path = std::move(path), generation, startMs, retainTrackInfo,
        preGain = std::move(preGain)] {
        using Kind = LocalPlaybackUpdate::Kind;
        constexpr int kMaxReopenAttempts = 8;
        constexpr ULONGLONG kReopenIntervalMs = 200;
        constexpr int64_t kStablePlaybackMs = 250;
        bool trackInfoReady = retainTrackInfo, restoringOutput = false;
        int64_t position = startMs;
        int attempts = 0;
        while (!localCancel.load()) {
            const auto result = PlayFile(window, path, generation, position, trackInfoReady, restoringOutput, preGain);
            if (localCancel.load()) return;
            const auto resumeAt = localStopPosition.positionMs;
            if (resumeAt - position >= kStablePlaybackMs) attempts = 0;
            const bool invalidated = result.wasapiError == AUDCLNT_E_DEVICE_INVALIDATED ||
                result.wasapiError == AUDCLNT_E_RESOURCES_INVALIDATED;
            if (!(invalidated || (restoringOutput && result.openingOutput)) || attempts >= kMaxReopenAttempts) {
                PostLocalUpdate(window, { result.kind, generation });
                return;
            }
            if (!restoringOutput) {
                restoringOutput = true;
                PostLocalUpdate(window, { Kind::OutputReconnecting, generation, {}, resumeAt });
            }
            position = resumeAt;
            ++attempts;
            const auto retryAt = GetTickCount64() + kReopenIntervalMs;
            while (!localCancel.load() && GetTickCount64() < retryAt) Sleep(10);
        }
    });
}

void CancelLocalPlaybackWorker()
{
    localCancel.store(true);
}

LocalPlaybackStopPosition StopLocalPlaybackWorker(bool keepSpectrum)
{
    CancelLocalPlaybackWorker();
    if (localThread.joinable()) localThread.join();
    if (!keepSpectrum && localSpectrumActive) {
        CleanupShowCQT();
        localSpectrumActive = false;
    }
    std::lock_guard lock(playbackUpdatesMutex);
    playbackUpdates.clear();
    const auto position = localStopPosition;
    localStopPosition = {};
    return position;
}

std::vector<LocalPlaybackUpdate> TakeLocalPlaybackUpdates()
{
    std::lock_guard lock(playbackUpdatesMutex);
    std::vector<LocalPlaybackUpdate> result;
    result.swap(playbackUpdates);
    return result;
}
