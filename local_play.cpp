#define NOMINMAX
#include "local_play.h"
#include "IRPFFmpeg.h"
#include "audio_dsp.h"
#include "eq_window.h"
#include "metadata_decode.h"

#include <SDL2/SDL_image.h>
#include <avrt.h>
#include <mmsystem.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <atomic>
#include <array>
#include <condition_variable>
#include <filesystem>
#include <limits>
#include <optional>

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

bool SupportsLocalCoverEditing(const std::wstring& path)
{
    const auto ext = fs::path(path).extension().wstring();
    return _wcsicmp(ext.c_str(), L".mp3") == 0 || _wcsicmp(ext.c_str(), L".flac") == 0;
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
    constexpr const wchar_t* formats[] = { L".mp3", L".flac", L".wav", L".m4a",
        L".aac", L".ogg", L".opus" };
    for (; it != end && !error; it.increment(error)) {
        if (token.load() != revision) return;
        const auto& entry = *it;
        std::error_code statusError;
        const auto status = entry.status(statusError);
        if (statusError) continue;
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

    const size_t nameOffset = folder.size() + (folder.back() != L'\\' && folder.back() != L'/');
    const auto byName = [nameOffset](const auto& left, const auto& right) {
        const int logical = StrCmpLogicalW(left.c_str() + nameOffset, right.c_str() + nameOffset);
        return logical != 0 ? logical < 0 : left < right;
    };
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
        return decoder && avcodec_parameters_to_context(decoder, format->streams[stream]->codecpar) >= 0 &&
            avcodec_open2(decoder, codec, nullptr) >= 0;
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
        info.title = Tag("title");
        if (info.title.empty()) info.title = fs::path(path).stem().wstring();
        info.artist = Tag("artist");
        info.album = Tag("album");
        int64_t duration = format->duration;
        const auto* audio = format->streams[stream];
        if (audio->duration > 0) {
            duration = av_rescale_q(audio->duration, audio->time_base, { 1, AV_TIME_BASE });
        }
        if (duration > 0) {
            info.durationSeconds = static_cast<int>((std::min)(
                av_rescale_rnd(duration, 1, AV_TIME_BASE, AV_ROUND_UP),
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

LocalCoverStatus AddMp3Picture(HANDLE input, HANDLE output, uint64_t size, const LocalArtworkImage& image,
    const std::function<bool()>& wanted)
{
    uint8_t header[10]{};
    if (!ReadCoverBytes(input, header, sizeof(header))) return LocalCoverStatus::Failed;
    const bool hasId3 = std::memcmp(header, "ID3", 3) == 0;
    const int version = hasId3 ? header[3] : 3;
    std::vector<uint8_t> oldTag;
    if (hasId3) {
        // Leave the original frames and padding intact. Do not rewrite extended,
        // globally unsynchronized or footer-bearing tags with this narrow writer.
        if ((version != 3 && version != 4) || header[4] || header[5] ||
            ((header[6] | header[7] | header[8] | header[9]) & 0x80)) return LocalCoverStatus::Unsupported;
        const uint32_t tagSize = CoverNumber(header + 6, 7);
        if (tagSize > 16 * 1024 * 1024 || tagSize + sizeof(header) >= size)
            return LocalCoverStatus::Unsupported;
        oldTag.resize(tagSize);
        if (!ReadCoverBytes(input, oldTag.data(), tagSize)) return LocalCoverStatus::Failed;
        size -= tagSize + sizeof(header);
        size_t offset = 0;
        while (offset < oldTag.size() && oldTag[offset] != 0) {
            if (oldTag.size() - offset < 10) return LocalCoverStatus::Unsupported;
            const auto* frame = oldTag.data() + offset;
            if (std::memcmp(frame, "APIC", 4) == 0) return LocalCoverStatus::AlreadyPresent;
            if (version == 4 && ((frame[4] | frame[5] | frame[6] | frame[7]) & 0x80))
                return LocalCoverStatus::Unsupported;
            const uint32_t frameSize = CoverNumber(frame + 4, version == 4 ? 7 : 8);
            if (frameSize > oldTag.size() - offset - 10) return LocalCoverStatus::Unsupported;
            offset += 10 + frameSize;
        }
        if (std::any_of(oldTag.begin() + offset, oldTag.end(), [](uint8_t c) { return c != 0; }))
            return LocalCoverStatus::Unsupported;
    }
    else if (!SetFilePointerEx(input, {}, nullptr, FILE_BEGIN)) return LocalCoverStatus::Failed;

    constexpr char mime[] = "image/jpeg";
    const auto payloadSize = static_cast<uint32_t>(image.jpeg.size() + sizeof(mime) + 3);
    std::vector<uint8_t> prefix{ 'I', 'D', '3', static_cast<uint8_t>(version), 0, 0 };
    AppendCoverNumber(prefix, static_cast<uint32_t>(oldTag.size()) + 10 + payloadSize, 7);
    prefix.insert(prefix.end(), { 'A', 'P', 'I', 'C' });
    AppendCoverNumber(prefix, payloadSize, version == 4 ? 7 : 8);
    prefix.insert(prefix.end(), { 0, 0, 0 }); // Frame flags and text encoding.
    prefix.insert(prefix.end(), std::begin(mime), std::end(mime));
    prefix.insert(prefix.end(), { 3, 0 }); // Front cover, empty description.
    return WriteCoverBytes(output, prefix.data(), static_cast<DWORD>(prefix.size())) &&
        WriteCoverBytes(output, image.jpeg.data(), static_cast<DWORD>(image.jpeg.size())) &&
        WriteCoverBytes(output, oldTag.data(), static_cast<DWORD>(oldTag.size())) &&
        CopyCoverBytes(input, output, size, wanted) ? LocalCoverStatus::Saved : LocalCoverStatus::Failed;
}

LocalCoverStatus AddFlacPicture(HANDLE input, HANDLE output, uint64_t size, const LocalArtworkImage& image,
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
    AppendCoverNumber(picture, (last ? 0x86000000u : 0x06000000u) | length);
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

    while (!last) {
        uint8_t block[4]{};
        if (size < sizeof(block) || !wanted() || !ReadCoverBytes(input, block, sizeof(block)))
            return LocalCoverStatus::Failed;
        const auto type = block[0] & 0x7f;
        if (type == 6) return LocalCoverStatus::AlreadyPresent;
        if (type == 0 || type == 127) return LocalCoverStatus::Unsupported;
        last = (block[0] & 0x80) != 0;
        block[0] = 0;
        const auto blockLength = CoverNumber(block, 8);
        block[0] = static_cast<uint8_t>(type | (last ? 0x80 : 0));
        size -= sizeof(block);
        if (blockLength > size || !WriteCoverBytes(output, block, sizeof(block)) ||
            !CopyCoverBytes(input, output, blockLength, wanted)) return LocalCoverStatus::Failed;
        size -= blockLength;
    }
    return size && CopyCoverBytes(input, output, size, wanted) ? LocalCoverStatus::Saved : LocalCoverStatus::Failed;
}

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
    auto status = mp3 ? AddMp3Picture(input.get(), output.get(), size, preview.image, wanted) :
        AddFlacPicture(input.get(), output.get(), size, preview.image, wanted);
    if (status == LocalCoverStatus::Saved && !FlushFileBuffers(output.get())) status = LocalCoverStatus::Failed;
    output.reset();

    if (status == LocalCoverStatus::Saved) {
        InputFile check;
        if (!wanted() || !check.Open(temp.wstring(), {}, false) ||
            check.Info(temp.wstring()).artwork != preview.image.jpeg)
            status = LocalCoverStatus::Failed;
    }
    if (status == LocalCoverStatus::Saved) {
        const auto byPath = OpenCoverFile(path, FILE_READ_ATTRIBUTES, share, OPEN_EXISTING);
        if (!byPath || !GetFileInformationByHandle(byPath.get(), &current) || !SameCoverSource(preview.source, current))
            status = LocalCoverStatus::Changed;
    }
    LocalCoverResult result{ status };
    if (status == LocalCoverStatus::Saved) {
        if (!wanted()) result.status = LocalCoverStatus::Failed;
        else if (ReplaceFileW(path.c_str(), temp.c_str(), backup.c_str(), 0, nullptr, nullptr)) {
            input.reset();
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

LocalCoverResult FindLocalCover(const std::wstring& path, const std::function<bool()>& wanted)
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
        for (unsigned i = 0; i < input.format->nb_streams; ++i) {
            if (input.format->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC)
                return { LocalCoverStatus::AlreadyPresent };
        }
        const auto tag = [&](const char* name) -> std::wstring {
            auto value = input.Tag(name);
            const auto first = value.find_first_not_of(L" \t\r\n");
            if (first == std::wstring::npos) return {};
            return value.substr(first, value.find_last_not_of(L" \t\r\n") - first + 1);
        };
        preview->artist = tag("artist");
        preview->title = tag("title");
        preview->album = tag("album");
        if (preview->artist.empty() || preview->title.empty()) return { LocalCoverStatus::MissingTags };
        BY_HANDLE_FILE_INFORMATION after{};
        if (!GetFileInformationByHandle(snapshot.get(), &after) || !SameCoverSource(preview->source, after))
            return { LocalCoverStatus::Changed };
    }
    if (!wanted()) return {};
    auto candidates = FindLocalArtworkCandidates(preview->artist, preview->title, preview->album, wanted);
    preview->image = LoadNextLocalArtwork(candidates, wanted);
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
                result = FindLocalCover(request.path, wanted);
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
        if (scan) {
            LocalLibraryUpdate result{ LocalLibraryUpdate::Kind::Scan, request.revision };
            result.path = request.folder;
            ScanFolder(result, request.restoreRoot, scanToken, request.token);
            PostLibraryResult(request, std::move(result));
        }
        else {
            for (const auto& path : request.files) {
                if (scanToken.load() != request.token) break;
                LocalLibraryUpdate result{ LocalLibraryUpdate::Kind::Track, request.revision };
                result.path = path;
                InputFile input;
                AVIOInterruptCB interrupt{ [](void* opaque) -> int {
                    return scanToken.load() != static_cast<LibraryRequest*>(opaque)->token;
                }, &request };
                if (input.Open(path, interrupt, false)) {
                    result.info = input.Info(path);
                    result.info.thumbnail = MakeThumbnail(result.info.artwork);
                    result.info.artwork = {};
                }
                PostLibraryResult(request, std::move(result));
            }
        }
    }
}

std::mutex playbackUpdatesMutex;
std::vector<LocalPlaybackUpdate> playbackUpdates;
std::atomic_bool localCancel{ false };
std::thread localThread;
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

    ~AudioOutput()
    {
        if (started) client->Stop();
        render.Reset();
        client.Reset();
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (SUCCEEDED(com)) CoUninitialize();
    }

    bool Open()
    {
        if (FAILED(com)) return false;
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> endpoint;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(enumerator.GetAddressOf()))) ||
            FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, endpoint.GetAddressOf())) ||
            FAILED(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(client.GetAddressOf())))) return false;
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = Channels;
        format.nSamplesPerSec = Rate;
        format.wBitsPerSample = sizeof(float) * 8;
        format.nBlockAlign = Channels * sizeof(float);
        format.nAvgBytesPerSec = Rate * format.nBlockAlign;
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                1000000, 0, &format, nullptr)) ||
            FAILED(client->GetBufferSize(&capacity)) || !capacity ||
            FAILED(client->GetService(IID_PPV_ARGS(render.GetAddressOf())))) return false;
        ResetRealtimeAudioDspState();
        ResetLimiterGainRider();
        if (g_hMainWnd && !localCancel.load()) {
            ClearShowCQTAudioBuffer();
            InitShowCQT();
            localSpectrumActive = true;
        }
        return true;
    }

    bool Write(const float* audio, int frames, int64_t& submitted, int& elapsed)
    {
        while (frames > 0 && !localCancel.load()) {
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding)) || padding > capacity) return false;
            const UINT32 count = (std::min)(capacity - padding, static_cast<UINT32>(frames));
            if (!count) {
                Sleep(3);
                continue;
            }
            elapsed = static_cast<int>((std::max)(int64_t{}, submitted - padding) / Rate);
            BYTE* data = nullptr;
            if (FAILED(render->GetBuffer(count, &data))) return false;
            memcpy(data, audio, count * Channels * sizeof(float));
            if (FAILED(render->ReleaseBuffer(count, 0))) return false;
            if (!started) {
                if (FAILED(client->Start())) return false;
                started = true;
            }
            ProcessAudioForShowCQT(audio, count, Rate, Channels);
            submitted += count;
            frames -= count;
            audio += count * Channels;
        }
        return !localCancel.load();
    }

    bool Drain()
    {
        while (!localCancel.load()) {
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) return false;
            if (!padding) return true;
            Sleep(3);
        }
        return false;
    }
};

struct LocalAudio {
    const unsigned long generation;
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
        if (loadedEffects & 1) AnalyzeLufsGainNormalizer(data, count, channels, rate);
        RemoveDCOffset(data, count, channels, rate);
        if (loadedEffects & 1) ApplyLufsGainNormalizer(data, count, channels, rate, generation);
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

    bool Process(int count, int& elapsed)
    {
        return ApplyEffects(count) && output.Write(samples.data(), count, submitted, elapsed);
    }

    bool Flush(int& elapsed)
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

    bool Convert(const AVFrame& frame, int& elapsed)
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
        const int capacity = swr_get_out_samples(swr, frame.nb_samples);
        if (capacity <= 0 || capacity > output.Rate * 4) return false;
        samples.resize(static_cast<size_t>(capacity) * output.Channels);
        uint8_t* destination[] = { reinterpret_cast<uint8_t*>(samples.data()) };
        const int count = swr_convert(swr, destination, capacity,
            const_cast<const uint8_t**>(frame.extended_data), frame.nb_samples);
        if (count < 0) return false;
        if (!Process(count, elapsed)) {
            outputFailed = true;
            return false;
        }
        return true;
    }
};

template<class Consume>
bool DecodeLocalAudio(InputFile& file, Consume consume)
{
    const auto freePacket = [](AVPacket* packet) { av_packet_free(&packet); };
    const auto freeFrame = [](AVFrame* frame) { av_frame_free(&frame); };
    std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
    std::unique_ptr<AVFrame, decltype(freeFrame)> frame(av_frame_alloc(), freeFrame);
    if (!packet || !frame) return false;

    const auto decode = [&](AVPacket* input) {
        if (avcodec_send_packet(file.decoder, input) < 0) return false;
        while (!localCancel.load()) {
            const int result = avcodec_receive_frame(file.decoder, frame.get());
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return true;
            if (result < 0 || !consume(*frame)) return false;
            av_frame_unref(frame.get());
        }
        return false;
    };

    while (!localCancel.load()) {
        const int read = av_read_frame(file.format, packet.get());
        if (read == AVERROR_EOF) return decode(nullptr);
        if (read < 0) break;
        const bool ok = packet->stream_index != file.stream || decode(packet.get());
        av_packet_unref(packet.get());
        if (!ok) break;
    }
    return false;
}

LocalPlaybackUpdate::Kind PlayFile(HWND window, const std::wstring& path, unsigned long generation)
{
    using Kind = LocalPlaybackUpdate::Kind;
    InputFile file;
    AVIOInterruptCB interrupt{ [](void*) -> int { return localCancel.load(); }, nullptr };
    if (!file.Open(path, interrupt, true) || localCancel.load()) return Kind::FileError;
    LocalAudio audio{ generation };
    if (!audio.OpenFilters() || !audio.output.Open()) return Kind::OutputError;
    PostLocalUpdate(window, { Kind::Ready, generation, file.Info(path) });

    int elapsed = 0, lastReported = 0;
    const bool decoded = DecodeLocalAudio(file, [&](const AVFrame& frame) {
        if (!audio.Convert(frame, elapsed)) return false;
        if (elapsed != lastReported) {
            lastReported = elapsed;
            PostLocalUpdate(window, { Kind::Position, generation, {}, elapsed });
        }
        return true;
    });
    if (!decoded || !audio.Flush(elapsed)) return audio.outputFailed ? Kind::OutputError : Kind::FileError;
    if (!audio.submitted) return Kind::FileError;
    return audio.output.Drain() ? Kind::End : Kind::OutputError;
}

} // namespace

void RequestLocalFolderScan(HWND window, unsigned revision, const std::wstring& folder,
    const std::wstring& restoreRoot)
{
    std::lock_guard lock(libraryMutex);
    if (libraryClosing) return;
    const auto token = ++scanToken;
    probeRequest.reset();
    scanRequest.reset();
    libraryUpdates.clear();
    if (!folder.empty()) scanRequest = LibraryRequest{ window, revision, token, folder, {}, restoreRoot };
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

std::vector<LocalLibraryUpdate> TakeLocalLibraryUpdates()
{
    std::lock_guard lock(libraryMutex);
    std::vector<LocalLibraryUpdate> result;
    result.swap(libraryUpdates);
    return result;
}

UINT_PTR RequestLocalCover(HWND dialog, LocalCoverRequest request)
{
    std::lock_guard lock(coverJobMutex);
    if (coverJobsClosing) return 0;
    const UINT_PTR token = ++coverJobToken;
    readyCoverResult.reset();
    pendingCoverJob = LocalCoverJob{ dialog, token, std::move(request) };
    if (!coverJobThread.joinable()) coverJobThread = std::thread(LocalCoverLoop);
    coverJobWake.notify_one();
    return token;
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
    readyCoverResult.reset();
}

void ShutdownLocalLibrary()
{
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
        readyCoverResult.reset();
    }
    coverJobWake.notify_one();
    if (libraryThread.joinable()) libraryThread.join();
    if (coverJobThread.joinable()) coverJobThread.join();
}

void UpdateLocalPlaybackEffects()
{
    effects.store((g_enableLufsGainNormalizer ? 1u : 0u) |
        (g_enableSpeechIntelligibilityCompressor ? 2u : 0u) | (g_enableDeepBass ? 4u : 0u) |
        (g_enableStereoWidth ? 8u : 0u) | (g_enableExciter ? 16u : 0u) |
        (g_enableLimiterGainRider ? 32u : 0u) |
        (static_cast<unsigned>(std::clamp(g_stereoWidthPercent, 0, 100)) << 8));
}

void StartLocalPlaybackWorker(HWND window, std::wstring path, unsigned long generation)
{
    localCancel.store(false);
    localThread = std::thread([window, path = std::move(path), generation] {
        const auto result = PlayFile(window, path, generation);
        PostLocalUpdate(window, { result, generation });
    });
}

void CancelLocalPlaybackWorker()
{
    localCancel.store(true);
}

void StopLocalPlaybackWorker(bool keepSpectrum)
{
    CancelLocalPlaybackWorker();
    if (localThread.joinable()) localThread.join();
    if (!keepSpectrum && localSpectrumActive) {
        CleanupShowCQT();
        localSpectrumActive = false;
    }
    std::lock_guard lock(playbackUpdatesMutex);
    playbackUpdates.clear();
}

std::vector<LocalPlaybackUpdate> TakeLocalPlaybackUpdates()
{
    std::lock_guard lock(playbackUpdatesMutex);
    std::vector<LocalPlaybackUpdate> result;
    result.swap(playbackUpdates);
    return result;
}
