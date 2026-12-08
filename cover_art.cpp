#include "cover_art.h"
#include "IRPFFmpeg.h"
#include "util.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <gdiplus.h>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <wininet.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "windowscodecs.lib")

struct CoverLookupRequest {
    std::wstring name;
    std::wstring stationUrl;
    unsigned long generation = 0;
    bool stationArtwork = false;

    bool operator==(const CoverLookupRequest& other) const
    {
        return generation == other.generation && stationArtwork == other.stationArtwork &&
            name == other.name && stationUrl == other.stationUrl;
    }
};

static bool DownloadCoverToCurrentAndCache(const std::wstring& imageUrl, const CoverLookupRequest& cover);

enum class ThumbnailPhase { Cache, Reading, Network, Downloading, Ready };

struct StationThumbnailJob {
    StationThumbnailRequest request;
    ThumbnailPhase phase = ThumbnailPhase::Cache;
    bool wanted = true;
};

static std::mutex g_coverWorkMutex;
static std::condition_variable g_coverWorkReady;
static std::condition_variable g_thumbnailCacheWorkReady;
static std::condition_variable g_stationLogoWorkReady;
static std::atomic<bool> g_stopCoverArtwork{ false };
static HWND g_coverArtworkWindow = nullptr;
static std::thread g_coverLookupWorker;
static std::thread g_thumbnailCacheWorker;
static std::thread g_stationLogoWorker;
static CoverLookupRequest g_pendingCover;
static CoverLookupRequest g_lastQueuedCover;
static std::vector<StationThumbnailJob> g_stationThumbnailJobs;
static std::vector<StationThumbnailResult> g_readyThumbnails;

static bool IsCurrentCoverRequest(const CoverLookupRequest& cover)
{
    std::lock_guard<std::mutex> lock(g_coverWorkMutex);
    return !g_stopCoverArtwork.load() && cover.generation == g_playbackGeneration.load() &&
        g_lastQueuedCover == cover;
}

static void QueueArtwork(CoverLookupRequest cover)
{
    if (cover.name.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_coverWorkMutex);
        if (g_stopCoverArtwork.load() || cover.generation != g_playbackGeneration.load() ||
            g_lastQueuedCover == cover) return;
        g_pendingCover = std::move(cover);
        g_lastQueuedCover = g_pendingCover;
    }
    g_coverWorkReady.notify_one();
}

void QueueCoverLookup(const std::wstring& track, const std::wstring& stationUrl, unsigned long generation)
{
    QueueArtwork({ track, stationUrl, generation, false });
}

void QueueStationArtworkSearch(const std::wstring& stationName, const std::wstring& stationUrl, unsigned long generation)
{
    static const std::wregex codecSuffix(
        LR"(\s+\((?:HE-AAC(?:v[12])?|AAC\+?|MP3|OGG|OPUS|FLAC)(?:\s+[0-9]+\s*(?:k|kbps|kbit/s)?)?\)$)",
        std::regex_constants::icase);
    QueueArtwork({ std::regex_replace(stationName, codecSuffix, L""), stationUrl, generation, true });
}

void SetStationThumbnailRequests(const std::vector<StationThumbnailRequest>& requests)
{
    {
        std::lock_guard<std::mutex> lock(g_coverWorkMutex);
        if (g_stopCoverArtwork.load()) return;

        std::vector<StationThumbnailJob> jobs;
        jobs.reserve(requests.size() + 2);
        for (const auto& request : requests) {
            const auto previous = std::find_if(g_stationThumbnailJobs.begin(), g_stationThumbnailJobs.end(),
                [&](const StationThumbnailJob& job) { return job.request == request; });
            jobs.push_back({ request, previous == g_stationThumbnailJobs.end() ? ThumbnailPhase::Cache : previous->phase, true });
        }
        // Keep in-flight work until it finishes, but do not start stale jobs after scrolling.
        for (auto& previous : g_stationThumbnailJobs) {
            if ((previous.phase == ThumbnailPhase::Reading || previous.phase == ThumbnailPhase::Downloading) &&
                std::find(requests.begin(), requests.end(), previous.request) == requests.end()) {
                previous.wanted = false;
                jobs.push_back(std::move(previous));
            }
        }
        g_stationThumbnailJobs.swap(jobs);
    }
    g_thumbnailCacheWorkReady.notify_one();
    g_stationLogoWorkReady.notify_one();
}

std::vector<StationThumbnailResult> TakeStationThumbnailResults()
{
    std::lock_guard<std::mutex> lock(g_coverWorkMutex);
    std::vector<StationThumbnailResult> results;
    results.swap(g_readyThumbnails);
    g_stationThumbnailJobs.erase(std::remove_if(g_stationThumbnailJobs.begin(), g_stationThumbnailJobs.end(),
        [](const StationThumbnailJob& job) { return job.phase == ThumbnailPhase::Ready; }), g_stationThumbnailJobs.end());
    return results;
}

static bool is_image_url_valid(const std::wstring& url, DWORD minimumSize = 35000)
{
    if (url.empty()) return false;

    HINTERNET hInternet = InternetOpen(L"WinAmp/5.0", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!hInternet)
        return false;

    // Set timeouts
    DWORD timeout = 2000;
    InternetSetOption(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOption(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOption(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));

    HINTERNET hUrl = InternetOpenUrlW(hInternet, url.c_str(), nullptr, 0,
        INTERNET_FLAG_NO_UI |
        INTERNET_FLAG_NO_CACHE_WRITE |
        INTERNET_FLAG_PRAGMA_NOCACHE |
        INTERNET_FLAG_RELOAD, 0);

    bool isValid = false;

    if (hUrl)
    {
        wchar_t contentType[256] = { 0 };
        DWORD dwSize = sizeof(contentType);
        if (HttpQueryInfoW(hUrl, HTTP_QUERY_CONTENT_TYPE, contentType, &dwSize, nullptr))
        {
            std::wstring ct(contentType);
            std::transform(ct.begin(), ct.end(), ct.begin(), ::towlower);

            if (ct.find(L"image/webp") != std::wstring::npos)
            {
                isValid = false;
            }
            else if (ct.find(L"image/") != std::wstring::npos)
            {
                isValid = true;

                DWORD fileSize = 0;
                DWORD sizeLen = sizeof(fileSize);
                if (HttpQueryInfoW(hUrl, HTTP_QUERY_CONTENT_LENGTH | HTTP_QUERY_FLAG_NUMBER, &fileSize, &sizeLen, nullptr))
                {
                    isValid = (fileSize > minimumSize && fileSize < 1000000);
                }
            }
        }
        InternetCloseHandle(hUrl);
    }

    InternetCloseHandle(hInternet);

    return isValid;
}

//  HTTP GET через WinINet
static std::string SimpleHttpGet(const std::wstring& url, const std::function<bool()>& wanted = {},
    size_t maxBytes = 0)
{
    if (wanted && !wanted()) return {};
    HINTERNET hInternet = InternetOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:148.0) Gecko/20100101 Firefox/148.0",
        INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInternet) return "";
    if (maxBytes) {
        DWORD timeout = 2000;
        InternetSetOption(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
        InternetSetOption(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
        InternetSetOption(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
    }

    HINTERNET hConnect = InternetOpenUrlW(
        hInternet, url.c_str(),
        NULL, 0,
        INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE |
            (maxBytes ? INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_AUTH : 0),
        0);
    if (!hConnect) {
        InternetCloseHandle(hInternet);
        return "";
    }
    if (maxBytes) {
        DWORD status = 0, bytes = sizeof(status);
        if (!HttpQueryInfoW(hConnect, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &bytes, nullptr) ||
            status < 200 || status >= 300) {
            InternetCloseHandle(hConnect);
            InternetCloseHandle(hInternet);
            return {};
        }
    }

    std::string result;
    char buffer[8192];
    DWORD bytesRead = 0;
    const ULONGLONG started = GetTickCount64();
    for (;;) {
        if ((wanted && !wanted()) || !InternetReadFile(hConnect, buffer, sizeof(buffer) - 1, &bytesRead) ||
            (maxBytes && (bytesRead > maxBytes - result.size() || GetTickCount64() - started > 8000))) {
            if (maxBytes) result.clear();
            break;
        }
        if (!bytesRead) break;
        result.append(buffer, bytesRead);
    }

    InternetCloseHandle(hConnect);
    InternetCloseHandle(hInternet);
    return result;
}

static std::string url_encode_itunes(const std::string& s)
{
    std::string result;
    result.reserve(s.size() * 3);

    for (unsigned char c : s)
    {
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '*')
        {
            // безопасные символы
            result += (char)c;
        }
        else if (c == ' ')
        {
            // пробел = +
            result += '+';
        }
        else
        {
            // всё остальное
            char hex[4];
            snprintf(hex, sizeof(hex), "%%%02X", c);
            result += hex;
        }
    }
    return result;
}

static std::wstring ParseITunesArtwork(const std::string& json)
{
    const std::string key = "\"artworkUrl100\":\"";
    auto pos = json.find(key);
    if (pos == std::string::npos) return L"";

    pos += key.size();
    auto end = json.find('"', pos);
    if (end == std::string::npos) return L"";

    std::string artUrl = json.substr(pos, end - pos);

    // 100x100bb заменяем на 600x600bb
    auto sizePos = artUrl.find("100x100bb");
    if (sizePos != std::string::npos)
        artUrl.replace(sizePos, 9, "600x600bb");

    //LogToUI("iTunes artwork: " + artUrl);
    return utf8_to_wstring(artUrl);
}

// Разбиваем строку на отдельные имена
static std::vector<std::string> SplitArtists(const std::string& s)
{
    std::vector<std::string> result;
    std::string current;
    const size_t n = s.size();

    auto match_ci = [&](size_t pos, const char* token) -> bool {
        size_t len = strlen(token);
        if (pos + len > n) return false;
        for (size_t k = 0; k < len; ++k) {
            if (tolower((unsigned char)s[pos + k]) != tolower((unsigned char)token[k]))
                return false;
        }
        return true;
        };

    for (size_t i = 0; i < n; ++i)
    {
        bool isSep = false;
        size_t skip = 0; // сколько символов дополнительно пропустить

        // Односимвольные разделители
        if (s[i] == '&' || s[i] == ',' || s[i] == '/' || s[i] == '+')
        {
            isSep = true;
        }
        else
        {
            // многосимвольные разделители (case-insensitive)
            if (match_ci(i, "feat.")) { isSep = true; skip = 5 - 1; } // "feat."
            else if (match_ci(i, "feat ")) { isSep = true; skip = 5 - 1; } // "feat "
            else if (match_ci(i, "ft.")) { isSep = true; skip = 3 - 1; } // "ft."
            else if (match_ci(i, "ft ")) { isSep = true; skip = 3 - 1; } // "ft "
            else if (match_ci(i, "vs.")) {
                // допускаем "vs." как разделитель, но требуем пробел слева или справа (чтобы не резать слова)
                bool leftSpace = (i > 0 && s[i - 1] == ' ');
                bool rightSpace = (i + 3 < n && s[i + 3] == ' ');
                if (leftSpace || rightSpace) { isSep = true; skip = 3 - 1; }
            }
            else if (match_ci(i, "vs")) {
                // " vs " или "vs" окружённый пробелами
                if ((i > 0 && s[i - 1] == ' ') &&
                    (i + 2 == n || (i + 2 < n && s[i + 2] == ' '))) {
                    isSep = true; skip = 2 - 1;
                }
            }
            else if (s[i] == 'x' || s[i] == 'X') {
                // " x " как разделитель: проверяем границы
                if (i > 0 && i + 1 < n && s[i - 1] == ' ' && s[i + 1] == ' ')
                {
                    isSep = true;
                }
            }
                  
        }

        if (isSep)
        {
            // trim current
            size_t start = current.find_first_not_of(" \t");
            size_t end = current.find_last_not_of(" \t");
            if (start != std::string::npos)
                result.push_back(current.substr(start, end - start + 1));
            current.clear();

            // пропускаем дополнительные символы внутри разделителя
            if (skip > 0) {
                // убедимся, что безопасно увеличить i (skip уже <= n)
                size_t add = static_cast<size_t>(skip);
                i += add; // цикл прибавит ещё 1
            }
        }
        else
        {
            current += s[i];
        }
    }

    // последний токен
    size_t start = current.find_first_not_of(" \t");
    size_t end = current.find_last_not_of(" \t");
    if (start != std::string::npos)
        result.push_back(current.substr(start, end - start + 1));

    return result;
}

static bool IsArtistWordChar(unsigned char c)
{
    return std::isalnum(c) || c >= 0x80;
}

static bool ContainsArtistPhrase(const std::string& text,
    const std::string& phrase)
{
    if (phrase.empty() || text.size() < phrase.size())
        return false;

    size_t pos = 0;
    while ((pos = text.find(phrase, pos)) != std::string::npos) {
        const bool leftBoundary = (pos == 0) ||
            !IsArtistWordChar(static_cast<unsigned char>(text[pos - 1]));
        const size_t end = pos + phrase.size();
        const bool rightBoundary = (end >= text.size()) ||
            !IsArtistWordChar(static_cast<unsigned char>(text[end]));

        if (leftBoundary && rightBoundary)
            return true;

        ++pos;
    }

    return false;
}

static bool is_artist_part_match(const std::string& foundPart,
    const std::string& searchPart)
{
    if (foundPart == searchPart)
        return true;

    // Явное совпадение фразы по границам слов: "don omar" совпадёт
    // с "don omar lucenzo", но "don" не совпадёт с "madonna".
    return ContainsArtistPhrase(foundPart, searchPart) ||
        ContainsArtistPhrase(searchPart, foundPart);
}

static bool MatchArtists(const std::string& foundArtistLower,
    const std::string& searchArtistLower)
{
    // Быстрая проверка: полное совпадение
    if (foundArtistLower == searchArtistLower) return true;

    // Разбиваем оба на отдельные имена
    auto foundParts = SplitArtists(foundArtistLower);
    auto searchParts = SplitArtists(searchArtistLower);

    if (foundParts.empty() || searchParts.empty())
        return false;

    constexpr size_t kMinArtistTokenLen = 2;

    // Первый артист должен совпасть явно: точно или как фраза на границах слов.
    const std::string* primarySearchArtist = nullptr;
    for (const auto& sp : searchParts) {
        if (sp.size() >= kMinArtistTokenLen) {
            primarySearchArtist = &sp;
            break;
        }
    }

    if (!primarySearchArtist)
        return false;

    auto has_explicit_artist_match = [&](const std::string& searchPart) -> bool {
        for (const auto& fp : foundParts) {
            if (is_artist_part_match(fp, searchPart))
                return true;
        }
        return false;
        };

    if (!has_explicit_artist_match(*primarySearchArtist))
        return false;

    // Второй и остальные значимые артисты тоже должны совпасть явно.
    for (const auto& sp : searchParts)
    {
        if (&sp == primarySearchArtist)
            continue;

        if (sp.size() < kMinArtistTokenLen)
            continue; // игнорируем однобуквенные токены

        if (!has_explicit_artist_match(sp))
            return false;
    }

    return true;
}

static std::wstring ParseITunesArtworkFiltered(const std::string& json,
    const std::wstring& artistName,
    const std::wstring& trackName, const std::wstring* album = nullptr)
{
    const std::string trackKey = "\"trackName\":\"";
    const std::string artistKey = "\"artistName\":\"";
    const std::string artworkKey = "\"artworkUrl100\":\"";

    std::string artistLower = wstring_to_utf8(artistName);
    std::string trackLower = wstring_to_utf8(trackName);
    const auto lower = [](unsigned char c) { return static_cast<char>(std::tolower(c)); };
    std::transform(artistLower.begin(), artistLower.end(), artistLower.begin(), lower);
    std::transform(trackLower.begin(), trackLower.end(), trackLower.begin(), lower);
    std::wstring firstMatch;

    //LogToUI(json) ;

    std::string::size_type pos = 0;
    while ((pos = json.find(trackKey, pos)) != std::string::npos)
    {
        // Ищем начало объекта { — идём назад от trackName
        auto objStart = json.rfind('{', pos);
        if (objStart == std::string::npos) { pos++; continue; }

        // Ищем конец объекта } — идём вперёд от trackName
        auto objEnd = json.find('}', pos);
        if (objEnd == std::string::npos) break;

        // Вся запись целиком включая artworkUrl100 которая может быть до trackName
        std::string record = json.substr(objStart, objEnd - objStart + 1);

        // Извлекаем trackName
        std::string foundTrack;
        {
            auto p = record.find(trackKey);
            if (p == std::string::npos) { pos++; continue; }
            p += trackKey.size();
            auto e = record.find('"', p);
            if (e == std::string::npos) { pos++; continue; }
            foundTrack = record.substr(p, e - p);
        }

        // Извлекаем artistName
        std::string foundArtist;
        {
            auto p = record.find(artistKey);
            if (p != std::string::npos)
            {
                p += artistKey.size();
                auto e = record.find('"', p);
                if (e != std::string::npos)
                    foundArtist = record.substr(p, e - p);
            }
        }

        std::string foundTrackLower = foundTrack;
        std::string foundArtistLower = foundArtist;
        std::transform(foundTrackLower.begin(), foundTrackLower.end(),
            foundTrackLower.begin(), lower);
        std::transform(foundArtistLower.begin(), foundArtistLower.end(),
            foundArtistLower.begin(), lower);

        //LogToUI("iTunes кандидат: [" + foundArtist + "] - [" + foundTrack + "]");

        bool artistMatch = MatchArtists(foundArtistLower, artistLower);

        if (artistMatch && (!album || foundTrackLower == trackLower))
        {
            auto artPos = record.find(artworkKey);
            if (artPos != std::string::npos)
            {
                artPos += artworkKey.size();
                auto artEnd = record.find('"', artPos);
                if (artEnd != std::string::npos)
                {
                    std::string artUrl = record.substr(artPos, artEnd - artPos);
                    auto sizePos = artUrl.find("100x100bb");
                    if (sizePos != std::string::npos)
                        artUrl.replace(sizePos, 9, "600x600bb");
                    //LogToUI("iTunes matched: [" + foundArtist + "] - [" + foundTrack + "]");
                    auto imageUrl = utf8_to_wstring(artUrl);
                    if (!album || album->empty()) return imageUrl;
                    constexpr char albumKey[] = "\"collectionName\":\"";
                    const auto key = record.find(albumKey);
                    if (key != std::string::npos) {
                        const auto start = key + sizeof(albumKey) - 1;
                        const auto end = record.find('"', start);
                        if (end != std::string::npos && CompareStringOrdinal(
                            utf8_to_wstring(record.substr(start, end - start)).c_str(), -1,
                            album->c_str(), -1, TRUE) == CSTR_EQUAL) return imageUrl;
                    }
                    if (firstMatch.empty()) firstMatch = std::move(imageUrl);
                }
            }
        }

        pos = objEnd + 1; // переходим к следующей записи
    }
    return firstMatch;
}

static std::wstring TryITunes(const std::wstring& trackName)
{
    auto sep = trackName.find(L" - ");
    if (sep == std::wstring::npos)
    {
        // Нет разделителя - ищем всю строку как название песни
        std::string encoded = url_encode_itunes(wstring_to_utf8(trackName));

        std::string url = "https://itunes.apple.com/search?term=" + encoded +
			"&media=music&entity=song&limit=1"; //первую же запись берём без фильтрации, т.к. нет данных для фильтра
        return ParseITunesArtwork(SimpleHttpGet(utf8_to_wstring(url)));
    }
 
    std::wstring artistW = trackName.substr(0, sep);
    std::wstring trackW = trackName.substr(sep + 3);

    //LogToUI("TryITunes: " + wstring_to_utf8(trackName));

    std::string trackEncoded = url_encode_itunes(wstring_to_utf8(trackW));

    std::string url = "https://itunes.apple.com/search?term=" + trackEncoded +
        "&media=music&entity=song&attribute=songTerm&limit=25";

    std::string json = SimpleHttpGet(utf8_to_wstring(url));
    if (json.empty()) return L"";

    return ParseITunesArtworkFiltered(json, artistW, trackW);
}

// Last image URL used by the track artwork search.
static std::string OldUrlImage;

static constexpr uintmax_t COVER_CACHE_MAX_BYTES = 30ull * 1024ull * 1024ull;
static const wchar_t* COVER_CACHE_DIR = L"cover_cache";

static std::wstring TrimWideCopy(const std::wstring& text)
{
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos)
        return L"";

    const size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

static std::wstring TrackArtworkSearchQuery(std::wstring artist, std::wstring title)
{
    const auto quote = [](std::wstring& phrase) {
        std::replace(phrase.begin(), phrase.end(), L'"', L' ');
        phrase = TrimWideCopy(phrase);
        if (!phrase.empty()) phrase = L"\"" + phrase + L"\"";
    };
    quote(artist);
    quote(title);
    if (artist.empty()) return title;
    if (title.empty()) return artist;
    return artist + L" " + title;
}

static bool TryImageSearch(const std::wstring& name, bool stationArtwork, int maxCandidates,
    const std::function<bool()>& wanted, const std::function<bool(const std::wstring&)>& useImage,
    std::string& lastImage)
{
    const bool bounded = maxCandidates > 0;
    const std::string encoded = url_encode(wstring_to_utf8(name));
    const std::string url = stationArtwork
        ? "https://www.bing.com/images/async?q=" + encoded +
            "%20logo%20radio&first=1&count=35&relp=35&scenario=ImageBasicHover"
        : "https://www.bing.com/images/search?q=" + encoded +
            "%20cover%20art&form=HDRSC3&first=1&qft=+filterui:aspect-square";

    std::wstring headers =
        L"Accept: text/html,application/xhtml+xml\r\n"
        L"Accept-Language: en-US,en;q=0.9\r\n";

    HINTERNET hInternet = InternetOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:148.0) Gecko/20100101 Firefox/255.0",
        INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInternet) return false;
    if (bounded) {
        DWORD timeout = 2000;
        InternetSetOption(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
        InternetSetOption(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
        InternetSetOption(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
    }

    HINTERNET hConnect = InternetOpenUrlW(
        hInternet, utf8_to_wstring(url).c_str(),
        headers.c_str(), (DWORD)-1,
        INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE,
        0);
    if (!hConnect) { InternetCloseHandle(hInternet); return false; }

    std::string html;
    char buffer[8192];
    DWORD bytesRead = 0;
    const ULONGLONG started = GetTickCount64();
    while ((!bounded || (html.size() < 1024 * 1024 && wanted() && GetTickCount64() - started < 8000)) &&
        InternetReadFile(hConnect, buffer, sizeof(buffer) - 1, &bytesRead) && bytesRead > 0)
        html.append(buffer, bytesRead);

    InternetCloseHandle(hConnect);
    InternetCloseHandle(hInternet);

    if (html.empty()) return false;

    //LogToUI(html);

    const std::string key = "mediaurl=";
    std::string::size_type pos = 0;

    while ((pos = html.find(key, pos)) != std::string::npos)
    {
        if (!wanted()) return false;
        pos += key.size();

        auto end = html.find("&", pos);
        if (end == std::string::npos) break;

        // URL-decode
        std::string encodedUrl = html.substr(pos, end - pos);
        std::string decoded;
        decoded.reserve(encodedUrl.size());
        for (size_t i = 0; i < encodedUrl.size(); ++i)
        {
            if (encodedUrl[i] == '%' && i + 2 < encodedUrl.size())
            {
                char hex[3] = { encodedUrl[i + 1], encodedUrl[i + 2], 0 };
                decoded += (char)strtol(hex, nullptr, 16);
                i += 2;
            }
            else if (encodedUrl[i] == '+') decoded += ' ';
            else                           decoded += encodedUrl[i];
        }

        if (decoded.size() < 10) { pos++; continue; }

        if (lastImage == decoded) {
            pos++;
            continue;
        }

        lastImage = decoded;

        std::wstring decodedUrlW = utf8_to_wstring(decoded);

        if (decodedUrlW.find(L"i.ytimg.com") != std::wstring::npos) { pos++; continue; }
        if (decodedUrlW.find(L"youtube.com") != std::wstring::npos) { pos++; continue; }
        if (decodedUrlW.find(L"archive.org") != std::wstring::npos) { pos++; continue; }
        if (decodedUrlW.find(L"bing.com") != std::wstring::npos) { pos++; continue; }
        if (decodedUrlW.find(L"musik-sammler.de") != std::wstring::npos) { pos++; continue; }

        //LogToUI(wstring_to_utf8(decodedUrlW));

        if (bounded && maxCandidates-- == 0) break;
        if (useImage(decodedUrlW)) return true;

        pos++;
    }

    return false; // ни один не подошёл
}

static LocalArtworkImage NormalizeLocalArtwork(IWICImagingFactory* factory, std::string& data)
{
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT width = 0, height = 0;
    if (data.empty() || FAILED(factory->CreateStream(stream.GetAddressOf())) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(data.data()), static_cast<DWORD>(data.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
            decoder.GetAddressOf())) ||
        FAILED(decoder->GetFrame(0, frame.GetAddressOf())) || FAILED(frame->GetSize(&width, &height)) ||
        (std::min)(width, height) < 100 || (std::max)(width, height) > 4096) return {};

    const UINT side = (std::max)(width, height);
    const UINT outW = side > 800 ? width * 800 / side : width;
    const UINT outH = side > 800 ? height * 800 / side : height;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateBitmapScaler(scaler.GetAddressOf())) ||
        FAILED(scaler->Initialize(frame.Get(), outW, outH, WICBitmapInterpolationModeFant)) ||
        FAILED(factory->CreateFormatConverter(converter.GetAddressOf())) ||
        FAILED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
            nullptr, 0, WICBitmapPaletteTypeCustom))) return {};

    ComPtr<IStream> output;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> jpeg;
    ComPtr<IPropertyBag2> options;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, output.GetAddressOf())) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.GetAddressOf())) ||
        FAILED(encoder->Initialize(output.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(jpeg.GetAddressOf(), options.GetAddressOf()))) return {};

    wchar_t qualityName[] = L"ImageQuality";
    PROPBAG2 property{};
    property.pstrName = qualityName;
    VARIANT quality{};
    quality.vt = VT_R4;
    quality.fltVal = 0.93f;
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat24bppBGR;
    if (FAILED(options->Write(1, &property, &quality)) ||
        FAILED(jpeg->Initialize(options.Get())) || FAILED(jpeg->SetSize(outW, outH)) ||
        FAILED(jpeg->SetPixelFormat(&pixelFormat)) || !IsEqualGUID(pixelFormat, GUID_WICPixelFormat24bppBGR) ||
        FAILED(jpeg->WriteSource(converter.Get(), nullptr)) || FAILED(jpeg->Commit()) ||
        FAILED(encoder->Commit()) || FAILED(output->Seek({}, STREAM_SEEK_SET, nullptr))) return {};

    STATSTG stats{};
    if (FAILED(output->Stat(&stats, STATFLAG_NONAME)) || !stats.cbSize.QuadPart ||
        stats.cbSize.QuadPart > 2 * 1024 * 1024) return {};
    std::vector<uint8_t> bytes(stats.cbSize.LowPart);
    ULONG read = 0;
    if (FAILED(output->Read(bytes.data(), stats.cbSize.LowPart, &read)) || read != stats.cbSize.LowPart) return {};
    return { std::move(bytes), outW, outH };
}

static std::wstring LocalArtworkOriginalTitle(const std::wstring& title)
{
    const size_t start = title.find_last_of(L"([");
    if (start == std::wstring::npos || !start || start + 1 >= title.size() ||
        title.back() != (title[start] == L'(' ? L')' : L']')) return {};
    auto suffix = wstring_to_utf8(title.substr(start + 1, title.size() - start - 2));
    std::transform(suffix.begin(), suffix.end(), suffix.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (!ContainsArtistPhrase(suffix, "remix") && !ContainsArtistPhrase(suffix, "mix") &&
        !ContainsArtistPhrase(suffix, "edit")) return {};
    const auto end = title.find_last_not_of(L" \t\r\n", start - 1);
    return end == std::wstring::npos ? std::wstring{} : title.substr(0, end + 1);
}

LocalArtworkCandidates FindLocalArtworkCandidates(const std::wstring& artist, const std::wstring& title,
    const std::wstring& album, const std::function<bool()>& wanted, LocalArtworkSearch search)
{
    LocalArtworkCandidates result;
    const bool original = search == LocalArtworkSearch::OriginalVersion;
    const auto searchTitle = original ? LocalArtworkOriginalTitle(title) : title;
    if (artist.empty() || searchTitle.empty() || !wanted()) return result;
    const auto addUrl = [&](const std::wstring& url) {
        if (url.compare(0, 8, L"https://") == 0 &&
            std::find(result.urls.begin(), result.urls.end(), url) == result.urls.end()) {
            result.urls.push_back(url);
        }
        return false;
    };
    const auto term = url_encode_itunes(wstring_to_utf8(artist + L" " + searchTitle));
    const auto catalog = utf8_to_wstring("https://itunes.apple.com/search?term=" + term + "&media=music&entity=song&limit=25");
    addUrl(ParseITunesArtworkFiltered(SimpleHttpGet(catalog, wanted, 1024 * 1024), artist, searchTitle, &album));
    if (!wanted()) return {};
    std::string lastImage;
    TryImageSearch(TrackArtworkSearchQuery(artist, searchTitle), false, 24, wanted, addUrl, lastImage);
    return result;
}

LocalArtworkImage LoadNextLocalArtwork(LocalArtworkCandidates& candidates, const std::function<bool()>& wanted)
{
    if (!candidates.HasMore() || !wanted()) return {};
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(factory.GetAddressOf())))) {
        candidates.next = candidates.urls.size();
        return {};
    }
    while (candidates.HasMore() && wanted()) {
        auto data = SimpleHttpGet(candidates.urls[candidates.next++], wanted, 4 * 1024 * 1024);
        if (!wanted()) return {};
        auto image = NormalizeLocalArtwork(factory.Get(), data);
        if (!image.jpeg.empty()) return image;
    }
    return {};
}

static std::wstring NormalizeCoverCacheKey(const std::wstring& trackName)
{
    std::wstring key = TrimWideCopy(trackName);
    const size_t sep = key.find(L" - ");
    if (sep != std::wstring::npos) {
        const std::wstring artist = TrimWideCopy(key.substr(0, sep));
        const std::wstring title = TrimWideCopy(key.substr(sep + 3));
        if (!artist.empty() && !title.empty()) {
            key = artist + L" - " + title;
        }
    }

    bool prevSpace = false;
    std::wstring normalized;
    normalized.reserve(key.size());
    for (wchar_t ch : key) {
        if (std::iswspace(ch)) {
            if (!prevSpace) {
                normalized.push_back(L' ');
                prevSpace = true;
            }
            continue;
        }

        normalized.push_back(static_cast<wchar_t>(std::towlower(ch)));
        prevSpace = false;
    }

    return TrimWideCopy(normalized);
}

static uint64_t Fnv1a64Wide(const std::wstring& text)
{
    uint64_t hash = 14695981039346656037ull;
    for (wchar_t ch : text) {
        for (size_t i = 0; i < sizeof(wchar_t); ++i) {
            const auto byte = static_cast<unsigned char>((static_cast<unsigned int>(ch) >> (i * 8)) & 0xff);
            hash ^= byte;
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

static std::filesystem::path MakeCoverCachePath(const std::wstring& trackName)
{
    const std::wstring key = NormalizeCoverCacheKey(trackName);

    wchar_t hashBuf[17] = {};
    swprintf_s(hashBuf, L"%016llx", static_cast<unsigned long long>(Fnv1a64Wide(key)));

    return std::filesystem::path(COVER_CACHE_DIR) / hashBuf;
}

static std::filesystem::path MakeStationArtworkCachePath(const std::wstring& stationUrl)
{
    wchar_t filename[40] = {};
    swprintf_s(filename, L"station-artwork-%016llx", static_cast<unsigned long long>(Fnv1a64Wide(stationUrl)));
    return std::filesystem::path(COVER_CACHE_DIR) / filename;
}

static bool EnsureCoverCacheDirectory()
{
    std::error_code ec;
    std::filesystem::create_directories(COVER_CACHE_DIR, ec);
    if (ec) return false;
    const DWORD attributes = GetFileAttributesW(COVER_CACHE_DIR);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

static bool IsRegularNonEmptyFile(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) &&
        std::filesystem::file_size(path, ec) > 0 && !ec;
}

std::wstring FindCachedTrackArtwork(const std::wstring& trackName)
{
    if (trackName.empty()) return {};
    const auto path = MakeCoverCachePath(trackName);
    return IsRegularNonEmptyFile(path) ? path.wstring() : std::wstring{};
}

static bool IsCoverCacheEntryName(std::wstring_view name)
{
    const auto isHash = [](std::wstring_view key) {
        return key.size() == 16 && std::all_of(key.begin(), key.end(), [](wchar_t ch) {
            return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
        });
    };
    if (isHash(name)) return true;
    constexpr std::wstring_view artwork = L"station-artwork-";
    if (name.compare(0, artwork.size(), artwork) == 0) return isHash(name.substr(artwork.size()));

    constexpr std::wstring_view suffix = L".thumb";
    for (const std::wstring_view prefix : { L"station-track-", L"station-logo-", L"station-bing-" }) {
        if (name.size() == prefix.size() + 16 + suffix.size() &&
            name.compare(0, prefix.size(), prefix) == 0 &&
            name.compare(prefix.size() + 16, suffix.size(), suffix) == 0 &&
            isHash(name.substr(prefix.size(), 16))) return true;
    }
    return false;
}

static uintmax_t CoverCacheFileSize(const std::filesystem::path& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return 0;
    ULARGE_INTEGER size;
    size.LowPart = data.nFileSizeLow;
    size.HighPart = data.nFileSizeHigh;
    return size.QuadPart;
}

static bool IsCoverCacheTemporaryName(std::wstring_view name)
{
    // cover.tmp.station-artwork is a legacy image, not an unfinished download.
    if (name == L"cache.dat.tmp" || name == L"cover.tmp.station-logo") return true;
    const auto digits = [](std::wstring_view part) {
        return !part.empty() && std::all_of(part.begin(), part.end(), [](wchar_t ch) {
            return ch >= L'0' && ch <= L'9';
        });
    };
    constexpr std::wstring_view thumb = L"cover.tmp.station-thumb-";
    if (name.compare(0, thumb.size(), thumb) == 0) return digits(name.substr(thumb.size()));
    constexpr std::wstring_view download = L"cover.tmp.";
    if (name.compare(0, download.size(), download) != 0) return false;
    name.remove_prefix(download.size());
    const auto separator = name.find(L'.');
    return separator != std::wstring_view::npos &&
        digits(name.substr(0, separator)) && digits(name.substr(separator + 1));
}

static void RemoveStaleCoverCacheTemps()
{
    if (!EnsureCoverCacheDirectory()) return;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(COVER_CACHE_DIR, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        if (!IsCoverCacheTemporaryName(path.filename().native())) continue;
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            DeleteFileW(path.c_str());
        }
    }
}

struct CoverCacheRecord {
    std::wstring filename;
    uintmax_t size = 0;
    long long created = 0;
};

static std::map<std::wstring, CoverCacheRecord> g_coverCacheIndex;
static std::mutex g_coverCacheIndexMutex;
static bool g_coverCacheIndexLoaded = false;
static bool g_coverCacheIndexDirty = false;
static bool g_clearCoverCacheOnExit = false;

static long long FileTimeToUnixTime(const FILETIME& fileTime)
{
    ULARGE_INTEGER value;
    value.LowPart = fileTime.dwLowDateTime;
    value.HighPart = fileTime.dwHighDateTime;

    static const unsigned long long WINDOWS_TICK = 10000000ULL;
    static const unsigned long long SEC_TO_UNIX_EPOCH = 11644473600ULL;
    const unsigned long long seconds = value.QuadPart / WINDOWS_TICK;
    if (seconds <= SEC_TO_UNIX_EPOCH)
        return 0;

    return static_cast<long long>(seconds - SEC_TO_UNIX_EPOCH);
}

static bool TryGetFileCreationTime(const std::filesystem::path& path, long long& created)
{
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (GetFileAttributesExW(path.wstring().c_str(), GetFileExInfoStandard, &data)) {
        created = FileTimeToUnixTime(data.ftCreationTime);
        return created > 0;
    }

    return false;
}

static long long GetFileCreationTimeOrNow(const std::filesystem::path& path)
{
    long long created = 0;
    return TryGetFileCreationTime(path, created) ? created : static_cast<long long>(std::time(nullptr));
}

static void RebuildCoverCacheIndexFromDiskLocked()
{
    if (!EnsureCoverCacheDirectory())
        return;

    std::error_code ec;
    for (std::filesystem::directory_iterator it(COVER_CACHE_DIR, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        CoverCacheRecord record;
        record.filename = path.filename().wstring();
        if (!IsCoverCacheEntryName(record.filename)) continue;
        record.size = CoverCacheFileSize(path);
        if (record.size == 0) continue;
        record.created = GetFileCreationTimeOrNow(path);
        g_coverCacheIndex[record.filename] = record;
    }

    g_coverCacheIndexDirty = true;
}

static void LoadCoverCacheIndexLocked()
{
    if (g_coverCacheIndexLoaded)
        return;

    g_coverCacheIndexLoaded = true;
    if (!EnsureCoverCacheDirectory())
        return;

    const auto indexPath = std::filesystem::path(COVER_CACHE_DIR) / L"cache.dat";
    std::ifstream file;
    if (CoverCacheFileSize(indexPath) != 0) file.open(indexPath, std::ios::binary);
    if (!file.is_open()) {
        RebuildCoverCacheIndexFromDiskLocked();
        return;
    }

    std::string line;
    while (std::getline(file, line)) {
        std::istringstream lineStream(line);
        std::string filename;
        uintmax_t size = 0;
        long long created = 0;
        if (!(lineStream >> filename >> size >> created))
            continue;

        std::wstring wFilename = utf8_to_wstring(filename);
        if (!IsCoverCacheEntryName(wFilename)) continue;
        const std::filesystem::path cachePath = std::filesystem::path(COVER_CACHE_DIR) / wFilename;
        const uintmax_t actualSize = CoverCacheFileSize(cachePath);
        if (actualSize == 0)
            continue;

        CoverCacheRecord record;
        record.filename = wFilename;
        record.size = actualSize;
        record.created = created > 0 ? created : GetFileCreationTimeOrNow(cachePath);
        g_coverCacheIndex[record.filename] = record;
    }

    if (g_coverCacheIndex.empty()) {
        RebuildCoverCacheIndexFromDiskLocked();
    }
}

static void EnforceCoverCacheLimitLocked()
{
    uintmax_t totalSize = 0;
    for (const auto& pair : g_coverCacheIndex) {
        totalSize += pair.second.size;
    }

    if (totalSize <= COVER_CACHE_MAX_BYTES || !EnsureCoverCacheDirectory()) return;

    std::vector<decltype(g_coverCacheIndex)::iterator> oldestFirst;
    oldestFirst.reserve(g_coverCacheIndex.size());
    for (auto it = g_coverCacheIndex.begin(); it != g_coverCacheIndex.end(); ++it) oldestFirst.push_back(it);
    std::sort(oldestFirst.begin(), oldestFirst.end(), [](const auto& a, const auto& b) {
        if (a->second.created != b->second.created) return a->second.created < b->second.created;
        return a->first < b->first;
    });

    for (const auto oldest : oldestFirst) {
        if (totalSize <= COVER_CACHE_MAX_BYTES) break;
        const auto cachePath = std::filesystem::path(COVER_CACHE_DIR) / oldest->first;
        if (!DeleteFileW(cachePath.c_str())) {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) continue;
        }
        totalSize -= oldest->second.size;
        g_coverCacheIndex.erase(oldest);
        g_coverCacheIndexDirty = true;
    }
}

static void SynchronizeCoverCacheIndexWithDiskLocked()
{
    if (!EnsureCoverCacheDirectory())
        return;

    std::map<std::wstring, CoverCacheRecord> diskIndex;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(COVER_CACHE_DIR, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        const std::wstring filename = path.filename().wstring();
        if (!IsCoverCacheEntryName(filename)) continue;
        const uintmax_t size = CoverCacheFileSize(path);
        if (size == 0) continue;
        auto known = g_coverCacheIndex.find(filename);

        CoverCacheRecord record;
        if (known != g_coverCacheIndex.end()) {
            record = known->second;
        }
        else {
            record.filename = filename;
            record.created = GetFileCreationTimeOrNow(path);
            g_coverCacheIndexDirty = true;
        }

        record.filename = filename;

        long long created = 0;
        if (TryGetFileCreationTime(path, created) && record.created != created) {
            record.created = created;
            g_coverCacheIndexDirty = true;
        }
        if (record.size != size) {
            record.size = size;
            g_coverCacheIndexDirty = true;
        }

        diskIndex[filename] = record;
    }

    if (ec) return;
    if (diskIndex.size() != g_coverCacheIndex.size()) {
        g_coverCacheIndexDirty = true;
    }

    g_coverCacheIndex.swap(diskIndex);
    EnforceCoverCacheLimitLocked();
}

static void ClearCoverCacheFilesLocked()
{
    if (!EnsureCoverCacheDirectory())
        return;

    bool changed = false;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(COVER_CACHE_DIR, ec)) {
        if (ec)
            break;

        std::error_code itemEc;
        if (!entry.is_regular_file(itemEc) || itemEc)
            continue;

        const std::wstring filename = entry.path().filename().wstring();
        if (filename == L"cover.jpg")
            continue;

        std::error_code removeEc;
        const bool removed = std::filesystem::remove(entry.path(), removeEc);
        if (removed && !removeEc)
            changed = true;
    }

    if (!g_coverCacheIndex.empty())
        changed = true;

    g_coverCacheIndex.clear();
    if (changed)
        g_coverCacheIndexDirty = true;
}

static void WriteCoverCacheIndexLocked()
{
    if (!EnsureCoverCacheDirectory()) return;
    const std::filesystem::path tempPath = std::filesystem::path(COVER_CACHE_DIR) / L"cache.dat.tmp";
    const std::filesystem::path indexPath = std::filesystem::path(COVER_CACHE_DIR) / L"cache.dat";

    std::ostringstream contents;
    for (const auto& pair : g_coverCacheIndex) {
        const CoverCacheRecord& record = pair.second;
        if (record.filename.empty() || record.size == 0)
            continue;

        contents << wstring_to_utf8(record.filename) << '\t'
            << record.size << '\t'
            << record.created << '\n';
    }
    if (!contents) return;
    const auto data = contents.str();
    if (data.size() > MAXDWORD) return;

    DeleteFileW(tempPath.c_str());
    const HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const bool saved = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
        written == data.size() && FlushFileBuffers(file);
    const bool closed = CloseHandle(file) != FALSE;
    if (saved && closed && MoveFileExW(tempPath.c_str(), indexPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        g_coverCacheIndexDirty = false;
    }
    else {
        DeleteFileW(tempPath.c_str());
    }
}

void SaveCoverCacheIndex()
{
    std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
    if (!g_coverCacheIndexLoaded && !g_clearCoverCacheOnExit)
        return;

    LoadCoverCacheIndexLocked();
    SynchronizeCoverCacheIndexWithDiskLocked();
    WriteCoverCacheIndexLocked();
}

void SetClearCoverCacheOnExit(bool enabled)
{
    std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
    g_clearCoverCacheOnExit = enabled;
}

bool IsClearCoverCacheOnExitEnabled()
{
    std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
    return g_clearCoverCacheOnExit;
}

void ClearCoverCacheNow()
{
    std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
    ClearCoverCacheFilesLocked();
    WriteCoverCacheIndexLocked();
}

static void UpdateCoverCacheRecord(const std::filesystem::path& cachePath, uintmax_t size)
{
    if (size == 0 || !IsCoverCacheEntryName(cachePath.filename().native()))
        return;

    std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
    LoadCoverCacheIndexLocked();

    const std::wstring filename = cachePath.filename().wstring();

    CoverCacheRecord& record = g_coverCacheIndex[filename];
    if (record.filename.empty()) {
        record.filename = filename;
        record.created = GetFileCreationTimeOrNow(cachePath);
        g_coverCacheIndexDirty = true;
    }

    long long created = 0;
    if (TryGetFileCreationTime(cachePath, created) && record.created != created) {
        record.created = created;
        g_coverCacheIndexDirty = true;
    }

    if (record.size != size) {
        record.size = size;
        g_coverCacheIndexDirty = true;
    }
}

static bool CopyFileOverwriteLocked(const std::filesystem::path& source,
    const std::filesystem::path& destination)
{
    std::lock_guard<std::mutex> lock(g_coverFileMutex);
    std::error_code ec;
    std::filesystem::copy_file(source, destination,
        std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

static bool PublishCurrentTrackCover(const std::filesystem::path& source, const CoverLookupRequest& cover)
{
    std::lock_guard<std::mutex> lock(g_coverWorkMutex);
    if (g_stopCoverArtwork.load() || cover.generation != g_playbackGeneration.load() ||
        !(g_lastQueuedCover == cover)) return false;
    return CopyFileOverwriteLocked(source, kCurrentTrackCoverFile);
}

static bool TryLoadCoverFromCache(const CoverLookupRequest& cover)
{
    if (!EnsureCoverCacheDirectory())
        return false;

    const std::filesystem::path cachePath = MakeCoverCachePath(cover.name);
    if (!IsRegularNonEmptyFile(cachePath))
        return false;

    return PublishCurrentTrackCover(cachePath, cover);
}

static bool SaveDownloadedCoverToCache(const std::filesystem::path& downloadedPath,
    const std::filesystem::path& cachePath)
{
    if (!IsRegularNonEmptyFile(downloadedPath) || !CopyFileOverwriteLocked(downloadedPath, cachePath))
        return false;

    std::error_code sizeEc;
    const uintmax_t fileSize = std::filesystem::file_size(cachePath, sizeEc);
    UpdateCoverCacheRecord(cachePath, sizeEc ? 0 : fileSize);

    {
        std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
        LoadCoverCacheIndexLocked();
        EnforceCoverCacheLimitLocked();
    }

    {
        std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
        if (g_coverCacheIndexLoaded) {
            WriteCoverCacheIndexLocked();
        }
    }
    return true;
}

static bool DownloadCoverToCurrentAndCache(const std::wstring& imageUrl,
    const CoverLookupRequest& cover)
{
    if (!EnsureCoverCacheDirectory())
        return false;

    std::wstring tempName = L"cover.tmp.";
    tempName += std::to_wstring(GetCurrentProcessId());
    tempName += L".";
    tempName += std::to_wstring(GetCurrentThreadId());
    const std::filesystem::path tempPath = std::filesystem::path(COVER_CACHE_DIR) / tempName;

    std::error_code ec;
    std::filesystem::remove(tempPath, ec);

    if (download_file(imageUrl, tempPath.wstring(), 1000, cover.stationArtwork ? 1000000 : 0) != S_OK ||
        !IsRegularNonEmptyFile(tempPath)) {
        std::filesystem::remove(tempPath, ec);
        return false;
    }

    SDL_Surface* surface = IMG_Load(wstring_to_utf8(tempPath.wstring()).c_str());
    if (!surface) {
        std::filesystem::remove(tempPath, ec);
        return false;
    }
    SDL_FreeSurface(surface);

    bool published = false;
    if (cover.stationArtwork) {
        published = IsCurrentCoverRequest(cover) &&
            SaveDownloadedCoverToCache(tempPath, MakeStationArtworkCachePath(cover.stationUrl));
    }
    else {
        published = PublishCurrentTrackCover(tempPath, cover);
        if (published) SaveDownloadedCoverToCache(tempPath, MakeCoverCachePath(cover.name));
    }
    std::filesystem::remove(tempPath, ec);
    return published;
}

static std::filesystem::path StationThumbnailPath(const StationThumbnailRequest& request)
{
    // Preserve the existing on-disk key for previously downloaded thumbnails.
    const wchar_t* kind = request.kind == StationThumbnailKind::ConfiguredLogo ? L"logo" :
        request.kind == StationThumbnailKind::SearchedLogo ? L"bing" : L"track";
    wchar_t filename[40] = {};
    swprintf_s(filename, L"station-%ls-%016llx.thumb", kind,
        static_cast<unsigned long long>(Fnv1a64Wide(request.source)));
    return std::filesystem::path(COVER_CACHE_DIR) / filename;
}

static constexpr size_t kThumbnailPixelCount = kStationThumbnailSize * kStationThumbnailSize;
static constexpr size_t kThumbnailBytes = kThumbnailPixelCount * sizeof(uint32_t);
static std::mutex g_thumbnailFileMutex;

static std::vector<uint32_t> ReadStationThumbnail(const std::filesystem::path& path)
{
    // Windows cannot replace the target while the thumbnail reader has it open.
    std::lock_guard<std::mutex> lock(g_thumbnailFileMutex);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file || file.tellg() != static_cast<std::streamoff>(kThumbnailBytes)) return {};
    std::vector<uint32_t> pixels(kThumbnailPixelCount);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(pixels.data()), kThumbnailBytes)) return {};
    return pixels;
}

static void SaveStationThumbnail(const std::filesystem::path& path, const std::vector<uint32_t>& pixels)
{
    if (pixels.size() != kThumbnailPixelCount || !EnsureCoverCacheDirectory()) return;
    const auto temp = std::filesystem::path(COVER_CACHE_DIR) /
        (L"cover.tmp.station-thumb-" + std::to_wstring(GetCurrentThreadId()));
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(pixels.data()), kThumbnailBytes);
    file.close();
    bool saved = false;
    if (file) {
        std::lock_guard<std::mutex> lock(g_thumbnailFileMutex);
        saved = MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    }
    if (!saved) {
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        return;
    }
    UpdateCoverCacheRecord(path, kThumbnailBytes);
    std::lock_guard<std::mutex> lock(g_coverCacheIndexMutex);
    EnforceCoverCacheLimitLocked();
}

void ApplyThumbnailCornerMask(std::vector<uint32_t>& pixels, int size)
{
    if (size <= 0 || pixels.size() != static_cast<size_t>(size) * size) return;
    const int radius = (std::min)(9, size / 2);
    for (int y = 0; y < radius; ++y) {
        for (int x = 0; x < radius; ++x) {
            const float opacity = std::clamp(radius + 0.5f -
                std::hypot(radius - x - 0.5f, radius - y - 0.5f), 0.0f, 1.0f);
            for (int row : { y, size - 1 - y }) {
                for (int column : { x, size - 1 - x }) {
                    auto& pixel = pixels[static_cast<size_t>(row) * size + column];
                    pixel = (pixel & 0x00FFFFFFu) | (static_cast<uint32_t>((pixel >> 24) * opacity + 0.5f) << 24);
                }
            }
        }
    }
}

static std::vector<uint32_t> MakeStationThumbnail(const std::filesystem::path& path, bool logo)
{
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec || bytes == 0 || bytes > 8 * 1024 * 1024) return {};
    Gdiplus::Bitmap source(path.c_str());
    const int width = static_cast<int>(source.GetWidth());
    const int height = static_cast<int>(source.GetHeight());
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return {};

    constexpr int size = kStationThumbnailSize;
    std::vector<uint32_t> pixels(kThumbnailPixelCount, 0);
    {
        Gdiplus::Bitmap target(size, size, size * sizeof(uint32_t), PixelFormat32bppARGB,
            reinterpret_cast<BYTE*>(pixels.data()));
        if (target.GetLastStatus() != Gdiplus::Ok) return {};
        Gdiplus::Graphics graphics(&target);
        graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        Gdiplus::ImageAttributes attributes;
        attributes.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
        const int side = (std::min)(width, height);
        const int destW = logo ? (std::max)(1, size * width / (std::max)(width, height)) : size;
        const int destH = logo ? (std::max)(1, size * height / (std::max)(width, height)) : size;
        const Gdiplus::Rect dest((size - destW) / 2, (size - destH) / 2, destW, destH);
        if (graphics.DrawImage(&source, dest,
            logo ? 0 : (width - side) / 2, logo ? 0 : (height - side) / 2,
            logo ? width : side, logo ? height : side, Gdiplus::UnitPixel, &attributes) != Gdiplus::Ok) return {};
    }

    ApplyThumbnailCornerMask(pixels, size);
    return pixels;
}

std::string FindCachedStationArtwork(const std::wstring& stationUrl)
{
    if (stationUrl.empty()) return {};
    const auto path = MakeStationArtworkCachePath(stationUrl);
    if (IsRegularNonEmptyFile(path)) return path.string();

    // Previous builds kept only one full-size station image without its URL.
    const auto legacy = std::filesystem::path(COVER_CACHE_DIR) / L"cover.tmp.station-artwork";
    if (!IsRegularNonEmptyFile(legacy)) return {};
    const auto thumbnail = ReadStationThumbnail(StationThumbnailPath({ stationUrl, StationThumbnailKind::SearchedLogo }));
    if (thumbnail.empty() || MakeStationThumbnail(legacy, true) != thumbnail) return {};
    return SaveDownloadedCoverToCache(legacy, path) ? path.string() : std::string{};
}

static void PostStationThumbnail(StationThumbnailResult result)
{
    bool notify;
    {
        std::lock_guard<std::mutex> lock(g_coverWorkMutex);
        if (g_stopCoverArtwork.load()) return;
        if (!result.freshPlaybackArtwork) {
            const auto job = std::find_if(g_stationThumbnailJobs.begin(), g_stationThumbnailJobs.end(),
                [&](const StationThumbnailJob& entry) { return entry.request == result.request; });
            if (job != g_stationThumbnailJobs.end()) {
                if (job->wanted) job->phase = ThumbnailPhase::Ready;
                else g_stationThumbnailJobs.erase(job);
            }
        }
        notify = g_readyThumbnails.empty();
        g_readyThumbnails.push_back(std::move(result));
    }
    if (notify) PostMessageW(g_coverArtworkWindow, WM_APP_STATION_THUMBNAIL, 0, 0);
}

static StationThumbnailRequest WaitForStationThumbnail(std::condition_variable& ready,
    ThumbnailPhase pending, ThumbnailPhase running)
{
    std::unique_lock<std::mutex> lock(g_coverWorkMutex);
    auto job = g_stationThumbnailJobs.end();
    ready.wait(lock, [&] {
        if (g_stopCoverArtwork.load()) return true;
        job = std::find_if(g_stationThumbnailJobs.begin(), g_stationThumbnailJobs.end(),
            [&](const StationThumbnailJob& entry) { return entry.wanted && entry.phase == pending; });
        return job != g_stationThumbnailJobs.end();
    });
    if (g_stopCoverArtwork.load()) return {};
    job->phase = running;
    return job->request;
}

static void LoadCachedStationThumbnails()
{
    for (;;) {
        auto request = WaitForStationThumbnail(g_thumbnailCacheWorkReady, ThumbnailPhase::Cache, ThumbnailPhase::Reading);
        if (request.source.empty()) return;
        const bool configuredLogo = request.kind == StationThumbnailKind::ConfiguredLogo;
        const bool remoteLogo = configuredLogo && (_wcsnicmp(request.source.c_str(), L"https://", 8) == 0 ||
            _wcsnicmp(request.source.c_str(), L"http://", 7) == 0);
        std::vector<uint32_t> pixels;
        if (!configuredLogo || remoteLogo) {
            pixels = ReadStationThumbnail(StationThumbnailPath(request));
        }
        else if (request.source.rfind(L"\\\\", 0) != 0 && request.source.find(L"://") == std::wstring::npos) {
            pixels = MakeStationThumbnail(request.source, true);
        }
        if (pixels.empty() && remoteLogo) {
            {
                std::lock_guard<std::mutex> lock(g_coverWorkMutex);
                const auto job = std::find_if(g_stationThumbnailJobs.begin(), g_stationThumbnailJobs.end(),
                    [&](const StationThumbnailJob& entry) { return entry.request == request; });
                if (job == g_stationThumbnailJobs.end()) continue;
                if (!job->wanted) {
                    g_stationThumbnailJobs.erase(job);
                    continue;
                }
                job->phase = ThumbnailPhase::Network;
            }
            g_stationLogoWorkReady.notify_one();
        }
        else {
            PostStationThumbnail({ std::move(request), std::move(pixels) });
        }
    }
}

static void DownloadStationLogos()
{
    for (;;) {
        auto request = WaitForStationThumbnail(g_stationLogoWorkReady, ThumbnailPhase::Network, ThumbnailPhase::Downloading);
        if (request.source.empty()) return;
        std::vector<uint32_t> pixels;
        if (EnsureCoverCacheDirectory()) {
            const auto temp = std::filesystem::path(COVER_CACHE_DIR) / L"cover.tmp.station-logo";
            if (download_file(request.source, temp.wstring(), 2000, 2 * 1024 * 1024) == S_OK) {
                pixels = MakeStationThumbnail(temp, true);
                SaveStationThumbnail(StationThumbnailPath(request), pixels);
            }
            std::error_code ec;
            std::filesystem::remove(temp, ec);
        }
        const bool retryable = pixels.empty();
        PostStationThumbnail({ std::move(request), std::move(pixels), false, retryable });
    }
}

static void LoadPlaybackArtwork()
{
    for (;;) {
        CoverLookupRequest cover;
        {
            std::unique_lock<std::mutex> lock(g_coverWorkMutex);
            g_coverWorkReady.wait(lock, [] { return g_stopCoverArtwork.load() || !g_pendingCover.name.empty(); });
            if (g_stopCoverArtwork.load()) return;
            cover = std::move(g_pendingCover);
            g_pendingCover = {};
        }
        if (!IsCurrentCoverRequest(cover)) continue;

        bool found = !cover.stationArtwork && TryLoadCoverFromCache(cover);
        if (!found && !cover.stationArtwork && IsCurrentCoverRequest(cover)) {
            const auto imageUrl = TryITunes(cover.name);
            found = !imageUrl.empty() && is_image_url_valid(imageUrl) &&
                IsCurrentCoverRequest(cover) && DownloadCoverToCurrentAndCache(imageUrl, cover);
        }
        if (!found && IsCurrentCoverRequest(cover)) {
            std::wstring query = cover.name;
            if (!cover.stationArtwork) {
                const auto separator = query.find(L" - ");
                query = separator == std::wstring::npos
                    ? TrackArtworkSearchQuery({}, std::move(query))
                    : TrackArtworkSearchQuery(query.substr(0, separator), query.substr(separator + 3));
            }
            std::string lastStationImage;
            auto& lastImage = cover.stationArtwork ? lastStationImage : OldUrlImage;
            found = TryImageSearch(query, cover.stationArtwork, cover.stationArtwork ? 5 : 0,
                [&] { return IsCurrentCoverRequest(cover); }, [&](const std::wstring& imageUrl) {
                    return is_image_url_valid(imageUrl, cover.stationArtwork ? 0 : 35000) &&
                        IsCurrentCoverRequest(cover) && DownloadCoverToCurrentAndCache(imageUrl, cover);
                }, lastImage);
        }
        if (!found || g_stopCoverArtwork.load()) continue;

        if (IsCurrentCoverRequest(cover)) {
            PostMessageW(g_coverArtworkWindow, WM_APP_COVER_DOWNLOADED, cover.generation, cover.stationArtwork);
        }

        if (!cover.stationUrl.empty() && (!cover.stationArtwork || IsCurrentCoverRequest(cover))) {
            const auto artworkPath = cover.stationArtwork ? MakeStationArtworkCachePath(cover.stationUrl) :
                std::filesystem::path(kCurrentTrackCoverFile);
            auto pixels = MakeStationThumbnail(artworkPath, cover.stationArtwork);
            if (!pixels.empty() && (!cover.stationArtwork || IsCurrentCoverRequest(cover))) {
                auto request = StationThumbnailRequest{ std::move(cover.stationUrl),
                    cover.stationArtwork ? StationThumbnailKind::SearchedLogo : StationThumbnailKind::TrackCover };
                SaveStationThumbnail(StationThumbnailPath(request), pixels);
                PostStationThumbnail({ std::move(request), std::move(pixels), true });
            }
        }
    }
}

void StartCoverArtworkWorkers()
{
    RemoveStaleCoverCacheTemps();
    g_coverArtworkWindow = g_hMainWnd;
    g_coverLookupWorker = std::thread(LoadPlaybackArtwork);
    g_thumbnailCacheWorker = std::thread(LoadCachedStationThumbnails);
    g_stationLogoWorker = std::thread(DownloadStationLogos);
}

void StopCoverArtworkWorkers()
{
    {
        std::lock_guard<std::mutex> lock(g_coverWorkMutex);
        g_stopCoverArtwork.store(true);
        g_pendingCover = {};
        g_stationThumbnailJobs.clear();
    }
    g_coverWorkReady.notify_one();
    g_thumbnailCacheWorkReady.notify_one();
    g_stationLogoWorkReady.notify_one();
    if (g_coverLookupWorker.joinable()) g_coverLookupWorker.join();
    if (g_thumbnailCacheWorker.joinable()) g_thumbnailCacheWorker.join();
    if (g_stationLogoWorker.joinable()) g_stationLogoWorker.join();
}




