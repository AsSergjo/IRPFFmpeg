#include "file_recording.h"
#include "IRPFFmpeg.h"
#include "cover_art.h"
#include "util.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <queue>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

static void RecordFlac(const std::string& filename, const std::string& track, bool& initialized);
static void RecordMp3(const std::string& filename, const std::string& track, bool& initialized);

struct RecordingFinalization {
    std::filesystem::path path;
    std::string track;
    bool adoptedTrack;
    bool flac;
};
static void QueueRecordingFinalization(RecordingFinalization job);

// Глобальные объекты для записи
// Структура для передачи данных в поток записи
struct AudioChunk {
    std::vector<float> data; // Float данные
    int sample_rate = 0;
    int channels = 0;
};

std::atomic<bool> g_is_recording(false);
std::atomic<bool> g_rec_semafor(false);
static std::thread g_recording_thread;
static std::queue<AudioChunk> g_recording_queue;
static std::mutex g_recording_mutex;
static std::condition_variable g_recording_ready;
static std::string g_recording_track;
static std::string g_recording_stream_url;
static unsigned long g_recording_min_generation = 0;

static bool IsUtf16HighSurrogate(wchar_t ch)
{
    return ch >= 0xD800 && ch <= 0xDBFF;
}

static bool IsUtf16LowSurrogate(wchar_t ch)
{
    return ch >= 0xDC00 && ch <= 0xDFFF;
}

static bool IsFilenameEmojiOrPresentationChar(wchar_t ch)
{
    const unsigned int code = static_cast<unsigned int>(ch);
    return code == 0x200D ||       // zero width joiner, used in emoji sequences
        code == 0x20E3 ||          // combining enclosing keycap
        (code >= 0xFE00 && code <= 0xFE0F) ||  // variation selectors
        (code >= 0x2600 && code <= 0x27BF);    // miscellaneous symbols/dingbats
}

static std::wstring SanitizeRecordingFileName(const std::wstring& name)
{
    std::wstring clean;
    clean.reserve(name.size());

    for (size_t i = 0; i < name.size(); ++i) {
        wchar_t ch = name[i];

        if (IsUtf16HighSurrogate(ch)) {
            if (i + 1 < name.size() && IsUtf16LowSurrogate(name[i + 1]))
                ++i;
            continue;
        }
        if (IsUtf16LowSurrogate(ch) || IsFilenameEmojiOrPresentationChar(ch))
            continue;

        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
            ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' ||
            ch == L'|' || ch == L'\r' || ch == L'\n' || ch == L'\t') {
            if (!clean.empty() && clean.back() != L'_')
                clean.push_back(L'_');
            continue;
        }

        clean.push_back(ch);
    }

    while (!clean.empty() && (clean.back() == L' ' || clean.back() == L'.' || clean.back() == L'_'))
        clean.pop_back();
    while (!clean.empty() && (clean.front() == L' ' || clean.front() == L'.' || clean.front() == L'_'))
        clean.erase(clean.begin());

    return clean.empty() ? L"recording" : clean;
}

static std::filesystem::path AllocateRecordingPath(const std::string& track,
    const std::wstring& stationName, bool flac, const std::filesystem::path& existing = {})
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path directory = existing.empty() ? fs::current_path(ec) / L"Rec" : existing.parent_path();
    if (ec) return {};
    fs::create_directories(directory, ec);
    if (ec) return {};

    std::wstring stem = SanitizeRecordingFileName(track.empty() ? stationName : utf8_to_wstring(track));
    if (track.empty()) {
        SYSTEMTIME now = {};
        GetLocalTime(&now);
        wchar_t timestamp[32];
        swprintf_s(timestamp, L" %04u-%02u-%02u_%02u-%02u-%02u", static_cast<unsigned>(now.wYear),
            static_cast<unsigned>(now.wMonth), static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
            static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond));
        stem += timestamp;
    }

    const wchar_t* extension = flac ? L".flac" : L".mp3";
    for (int number = 1; number <= 10000; ++number) {
        const std::wstring suffix = number == 1 ? L"" : L" (" + std::to_wstring(number) + L")";
        const fs::path path = directory / (stem + suffix + extension);
        if (!existing.empty()) {
            if (MoveFileW(existing.c_str(), path.c_str())) return path;
        }
        else {
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                CloseHandle(file);
                return path;
            }
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return {};
    }
    return {};
}

static void ReportRecordingStartFailure()
{
    g_rec_semafor.store(false);
    LogToUI("Recording: could not initialize output.");
    if (g_hMainWnd) PostMessageW(g_hMainWnd, WM_APP_RECORDING_STATE_CHANGED, 0, 0);
}

static bool WaitForRecordingChunk(AudioChunk& chunk)
{
    std::unique_lock<std::mutex> lock(g_recording_mutex);
    g_recording_ready.wait(lock, [] { return !g_is_recording.load() || !g_recording_queue.empty(); });
    if (g_recording_queue.empty()) return false;
    chunk = std::move(g_recording_queue.front());
    g_recording_queue.pop();
    return true;
}

void StartRecording(const std::string& track, const std::wstring& stationName,
    const std::string& streamUrl, unsigned long generation)
{
    if (g_is_recording.load()) return;
    if (g_recording_thread.joinable()) g_recording_thread.join();

    const bool flac = rec_is_flac;
    const auto path = AllocateRecordingPath(track, stationName, flac);
    if (path.empty()) {
        ReportRecordingStartFailure();
        return;
    }

    g_rec_semafor.store(true);
    {
        std::lock_guard<std::mutex> lock(g_recording_mutex);
        while (!g_recording_queue.empty()) g_recording_queue.pop();
        g_recording_track = track;
        g_recording_stream_url = streamUrl;
        g_recording_min_generation = generation;
        g_is_recording.store(true);
    }

    try {
        g_recording_thread = std::thread([path, track, flac] {
            const auto filename = wstring_to_utf8(path.native());
            bool initialized = false;
            if (flac) RecordFlac(filename, track, initialized);
            else RecordMp3(filename, track, initialized);
            if (initialized) {
                std::string finalTrack;
                {
                    std::lock_guard<std::mutex> lock(g_recording_mutex);
                    finalTrack = g_recording_track;
                }
                if (!finalTrack.empty()) {
                    QueueRecordingFinalization({ path, std::move(finalTrack), track.empty(), flac });
                }
                return;
            }
            const bool failedDuringRecording = g_is_recording.exchange(false);
            std::error_code ec;
            std::filesystem::remove(path, ec);
            if (failedDuringRecording) ReportRecordingStartFailure();
        });
    }
    catch (const std::system_error&) {
        g_is_recording.store(false);
        std::error_code ec;
        std::filesystem::remove(path, ec);
        ReportRecordingStartFailure();
    }
}

void StopRecording()
{
    g_rec_semafor.store(false);
    {
        std::lock_guard<std::mutex> lock(g_recording_mutex);
        g_is_recording.store(false);
    }
    g_recording_ready.notify_one();
    if (g_recording_thread.joinable()) g_recording_thread.join();
}

void UpdateRecordingTrack(const std::string& track, const std::string& streamUrl, unsigned long generation)
{
    if (track.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_recording_mutex);
        if (!g_is_recording.load() || streamUrl != g_recording_stream_url ||
            generation < g_recording_min_generation || track == g_recording_track) return;
        if (g_recording_track.empty()) {
            g_recording_track = track;
            return;
        }
    }
    StopRecording();
    StartRecording(track, {}, streamUrl, generation);
}

static std::pair<std::string, std::string> parseArtistTitle(const std::string& metadata) {
    // Ищем разделитель " - "
    size_t pos = metadata.find(" - ");
    if (pos == std::string::npos) {
        // Пробуем другие варианты
        pos = metadata.find("_-_");
        if (pos == std::string::npos) {
            pos = metadata.find("—");
        }
    }

    if (pos != std::string::npos) {
        std::string artist = metadata.substr(0, pos);
        std::string title = metadata.substr(pos + 3); // для " - "

        // Обрезаем пробелы
        auto trim = [](std::string& s) {
            s.erase(0, s.find_first_not_of(" \t\n\r\f\v"));
            s.erase(s.find_last_not_of(" \t\n\r\f\v") + 1);
            };

        trim(artist);
        trim(title);

        return { artist, title };
    }

    return { "", metadata };
}

static void RecordMp3(const std::string& current_filename, const std::string& track, bool& initialized) {
    // Параметры кодека
    int nb_channels = 2;
    int target_sample_rate = 48000; 
    constexpr int64_t bit_rate = 320000;
    constexpr int frame_size = 1152;  // Строго 1152 для MP3 (MPEG-1 Layer III)

    // Буферы и состояние
    std::vector<float> audio_fifo;
    int64_t total_samples_written = 0;
    int input_sample_rate = 0;

    // Контексты FFmpeg
    AVCodecContext* codec_ctx = nullptr;
    AVFormatContext* fmt_ctx = nullptr;
    AVStream* stream = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    SwrContext* swr_ctx = nullptr;

    auto cleanup = [&]() {
        av_packet_free(&pkt);
        av_frame_free(&frame);
        swr_free(&swr_ctx);
        if (codec_ctx) {
            av_channel_layout_uninit(&codec_ctx->ch_layout);
            avcodec_free_context(&codec_ctx);
        }
        if (fmt_ctx) {
            if (fmt_ctx->pb) avio_closep(&fmt_ctx->pb);
            avformat_free_context(fmt_ctx);
        }
        };

    AudioChunk chunk;
    while (WaitForRecordingChunk(chunk)) {

        
                
        if (!initialized) {

            input_sample_rate = chunk.sample_rate;
            target_sample_rate = input_sample_rate;
            if(input_sample_rate > 48000) target_sample_rate = 48000;
			nb_channels = chunk.channels;

            const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MP3);
            if (!codec) {
                //OutputDebugString(L"MP3 codec not found\n");
                cleanup();
                return;
            }

            codec_ctx = avcodec_alloc_context3(codec);
            if (!codec_ctx) {
                cleanup();
                return;
            }

            codec_ctx->sample_rate = target_sample_rate;
            codec_ctx->bit_rate = bit_rate;
            codec_ctx->time_base = AVRational{ 1, target_sample_rate };
            av_channel_layout_default(&codec_ctx->ch_layout, nb_channels);
            codec_ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;  // Стандарт для MP3

            if (avcodec_open2(codec_ctx, codec, nullptr) < 0) {
               // OutputDebugString(L"Failed to open MP3 codec\n");
                cleanup();
                return;
            }

            if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "mp3", current_filename.c_str()) < 0) {
                //OutputDebugString(L"Failed to allocate format context\n");
                cleanup();
                return;
            }

            stream = avformat_new_stream(fmt_ctx, codec);
            if (!stream) {
                //OutputDebugString(L"Failed to create stream\n");
                cleanup();
                return;
            }

            avcodec_parameters_from_context(stream->codecpar, codec_ctx);
            stream->time_base = codec_ctx->time_base;

            // Настройка ресемплера: 96000/48000/44100 → 48000 (целевая)
            swr_ctx = swr_alloc();
            if (!swr_ctx) {
                //OutputDebugString(L"Failed to allocate resampler\n");
                cleanup();
                return;
            }

            AVChannelLayout in_ch_layout, out_ch_layout;
            av_channel_layout_default(&in_ch_layout, nb_channels);
            av_channel_layout_copy(&out_ch_layout, &codec_ctx->ch_layout);

            av_opt_set_chlayout(swr_ctx, "in_chlayout", &in_ch_layout, 0);
            av_opt_set_chlayout(swr_ctx, "out_chlayout", &out_ch_layout, 0);
            av_opt_set_int(swr_ctx, "in_sample_rate", input_sample_rate, 0);
            av_opt_set_int(swr_ctx, "out_sample_rate", target_sample_rate, 0);
            av_opt_set_sample_fmt(swr_ctx, "in_sample_fmt", AV_SAMPLE_FMT_FLT, 0);   // WASAPI: packed float
            av_opt_set_sample_fmt(swr_ctx, "out_sample_fmt", AV_SAMPLE_FMT_FLTP, 0);  // MP3: planar float

            av_channel_layout_uninit(&in_ch_layout);
            av_channel_layout_uninit(&out_ch_layout);

            if (swr_init(swr_ctx) < 0) {
                //OutputDebugString(L"Failed to initialize resampler\n");
                cleanup();
                return;
            }

            if (!(fmt_ctx->oformat->flags & AVFMT_NOFILE)) {
                if (avio_open(&fmt_ctx->pb, current_filename.c_str(), AVIO_FLAG_WRITE) < 0) {
                    //OutputDebugString(L"Failed to open output file\n");
                    cleanup();
                    return;
                }
            }
            //METADATA
            auto [artist, title] = parseArtistTitle(track);
            if (!artist.empty()) av_dict_set(&fmt_ctx->metadata, "artist", artist.c_str(), 0);
            if (!title.empty()) av_dict_set(&fmt_ctx->metadata, "title", title.c_str(), 0);
            
            int ret_hdr = avformat_write_header(fmt_ctx, nullptr);
            if (ret_hdr < 0) {
                cleanup();
                return;
            }
             
            frame = av_frame_alloc();
            if (!frame) {
                cleanup();
                return;
            }

            frame->format = codec_ctx->sample_fmt;
            av_channel_layout_copy(&frame->ch_layout, &codec_ctx->ch_layout);
            frame->sample_rate = target_sample_rate;
            frame->nb_samples = frame_size;

            if (av_frame_get_buffer(frame, 0) < 0) {
                //OutputDebugString(L"Failed to allocate frame buffer\n");
                cleanup();
                return;
            }

            pkt = av_packet_alloc();
            if (!pkt) {
                cleanup();
                return;
            }

            initialized = true;

            if (input_sample_rate != target_sample_rate) {
                wchar_t msg[128];
                swprintf_s(msg, L"MP3 resampling: %d Hz → %d Hz\n", input_sample_rate, target_sample_rate);
                //OutputDebugString(msg);
            }
        }
        else if (chunk.sample_rate != input_sample_rate) {
            continue; // Пропускаем несогласованные чанки
        }

        // НАКОПЛЕНИЕ
        audio_fifo.insert(audio_fifo.end(), chunk.data.begin(), chunk.data.end());

        // ВАЖНО: правильный расчёт входных сэмплов 
        // Формула: in_samples = out_samples * (in_rate / out_rate)
        const int64_t in_samples_needed = av_rescale_rnd(
            frame_size,              // 1152 выходных сэмпла
            input_sample_rate,       // Например, 96000
            target_sample_rate,      // 48000
            AV_ROUND_UP
        );
        const size_t floats_needed = static_cast<size_t>(in_samples_needed) * nb_channels;

        // КОДИРОВАНИЕ 
        while (audio_fifo.size() >= floats_needed) {
            const uint8_t* in_data[1] = { reinterpret_cast<const uint8_t*>(audio_fifo.data()) };

            // Конвертируем с точным расчётом сэмплов
            int converted = swr_convert(
                swr_ctx,
                frame->data,
                frame_size,                      // Запрашиваем ровно 1152
                in_data,
                static_cast<int>(in_samples_needed)  // Отдаём рассчитанное количество
            );

            if (converted < 0) {
                //OutputDebugString(L"swr_convert error\n");
                break;
            }

            // MP3 ТРЕБУЕТ строго 1152 сэмпла на фрейм (MPEG-1 Layer III)
            if (converted != frame_size) {
                // Дозаполняем нулями до 1152 (защита от погрешностей ресемплера)
                for (int ch = 0; ch < nb_channels; ch++) {
                    float* channel_data = reinterpret_cast<float*>(frame->data[ch]);
                    std::fill(channel_data + converted, channel_data + frame_size, 0.0f);
                }
            }

            frame->nb_samples = frame_size;  // Гарантируем 1152
            frame->pts = total_samples_written;

            if (avcodec_send_frame(codec_ctx, frame) < 0) {
                //OutputDebugString(L"avcodec_send_frame failed (wrong sample count or format)\n");
                break;
            }

            while (avcodec_receive_packet(codec_ctx, pkt) == 0) {
                av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
                pkt->stream_index = stream->index;
                av_interleaved_write_frame(fmt_ctx, pkt);
                av_packet_unref(pkt);
            }

            audio_fifo.erase(audio_fifo.begin(), audio_fifo.begin() + floats_needed);
            total_samples_written += frame_size;
        }
    }

    // === ХВОСТ ===
    if (initialized && !audio_fifo.empty()) {
        int remaining = static_cast<int>(audio_fifo.size() / nb_channels);
        if (remaining > 0) {
            const uint8_t* in_data[1] = { reinterpret_cast<const uint8_t*>(audio_fifo.data()) };
            int converted = swr_convert(swr_ctx, frame->data, frame_size, in_data, remaining);

            if (converted > 0) {
                // Дозаполняем до 1152
                if (converted < frame_size) {
                    for (int ch = 0; ch < nb_channels; ch++) {
                        float* channel_data = reinterpret_cast<float*>(frame->data[ch]);
                        std::fill(channel_data + converted, channel_data + frame_size, 0.0f);
                    }
                }
                frame->nb_samples = frame_size;
                frame->pts = total_samples_written;

                if (avcodec_send_frame(codec_ctx, frame) >= 0) {
                    while (avcodec_receive_packet(codec_ctx, pkt) == 0) {
                        av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
                        pkt->stream_index = stream->index;
                        av_interleaved_write_frame(fmt_ctx, pkt);
                        av_packet_unref(pkt);
                    }
                }
            }
            swr_convert(swr_ctx, nullptr, 0, nullptr, 0);
        }
    }

    // === ФИНАЛИЗАЦИЯ ===
    if (initialized && codec_ctx && fmt_ctx) {
        avcodec_send_frame(codec_ctx, nullptr);
        while (avcodec_receive_packet(codec_ctx, pkt) == 0) {
            av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            av_interleaved_write_frame(fmt_ctx, pkt);
            av_packet_unref(pkt);
        }
        av_write_trailer(fmt_ctx);
    }

    cleanup();

}

static void RecordFlac(const std::string& current_filename, const std::string& track, bool& initialized) {
    int target_sample_rate = 48000;

    std::vector<float> audio_fifo;
    int64_t total_samples_written = 0;

    constexpr int nb_channels = 2;
    int input_sample_rate = 0;
    int input_channels = 2;

    AVCodecContext* codec_ctx = nullptr;
    AVFormatContext* fmt_ctx = nullptr;
    AVStream* stream = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    SwrContext* swr_ctx = nullptr;

    AudioChunk chunk;
    while (WaitForRecordingChunk(chunk)) {
        if (!initialized) {

            input_sample_rate = chunk.sample_rate;
            input_channels = chunk.channels;
			target_sample_rate = input_sample_rate;

            const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_FLAC);
            if (!codec) {
                //OutputDebugString(L"FLAC codec not found");
                return;
            }

            codec_ctx = avcodec_alloc_context3(codec);
            if (!codec_ctx) {
                //OutputDebugString(L"Failed to alloc codec_ctx");
                return;
            }

            // Жёстко задаём упакованный 16-bit (s16)
            codec_ctx->sample_fmt = AV_SAMPLE_FMT_S16;
            codec_ctx->sample_rate = target_sample_rate;
            codec_ctx->time_base = AVRational{ 1, target_sample_rate };
            av_channel_layout_default(&codec_ctx->ch_layout, nb_channels);
            // Обязательно синхронизируем channels
            codec_ctx->ch_layout.nb_channels  =  nb_channels;

            AVDictionary* codec_opts = nullptr;
            av_dict_set(&codec_opts, "compression_level", "8", 0);

            int ret = avcodec_open2(codec_ctx, codec, &codec_opts);
            av_dict_free(&codec_opts);
            if (ret < 0) {
                std::string ss = std::string("Failed to open FLAC codec");
                //OutputDebugStringA(ss.c_str());
                avcodec_free_context(&codec_ctx);
                return;
            }

            if (avformat_alloc_output_context2(&fmt_ctx, nullptr, nullptr, current_filename.c_str()) < 0) {
                //OutputDebugString(L"Failed to allocate format context");
                avcodec_free_context(&codec_ctx);
                return;
            }

            stream = avformat_new_stream(fmt_ctx, codec);
            if (!stream) {
                //OutputDebugString(L"Failed to create stream");
                avcodec_free_context(&codec_ctx);
                avformat_free_context(fmt_ctx);
                return;
            }

            avcodec_parameters_from_context(stream->codecpar, codec_ctx);
            stream->time_base = codec_ctx->time_base;

            // Ресемплер
            swr_ctx = swr_alloc();
            if (!swr_ctx) {
                //OutputDebugString(L"Failed to allocate resampler");
                avcodec_free_context(&codec_ctx);
                avformat_free_context(fmt_ctx);
                return;
            }

            AVChannelLayout in_ch_layout, out_ch_layout;
            av_channel_layout_default(&in_ch_layout, nb_channels);
            av_channel_layout_copy(&out_ch_layout, &codec_ctx->ch_layout);

            av_opt_set_chlayout(swr_ctx, "in_chlayout", &in_ch_layout, 0);
            av_opt_set_chlayout(swr_ctx, "out_chlayout", &out_ch_layout, 0);
            av_opt_set_int(swr_ctx, "in_sample_rate", input_sample_rate, 0);
            av_opt_set_int(swr_ctx, "out_sample_rate", target_sample_rate, 0);
            av_opt_set_sample_fmt(swr_ctx, "in_sample_fmt", AV_SAMPLE_FMT_FLT, 0); // WASAPI packed float
            av_opt_set_sample_fmt(swr_ctx, "out_sample_fmt", codec_ctx->sample_fmt, 0); // s16 packed

            av_channel_layout_uninit(&in_ch_layout);
            av_channel_layout_uninit(&out_ch_layout);

            if (swr_init(swr_ctx) < 0) {
                //OutputDebugString(L"Failed to initialize resampler");
                swr_free(&swr_ctx);
                avcodec_free_context(&codec_ctx);
                avformat_free_context(fmt_ctx);
                return;
            }

            if (!(fmt_ctx->oformat->flags & AVFMT_NOFILE)) {
                if (avio_open(&fmt_ctx->pb, current_filename.c_str(), AVIO_FLAG_WRITE) < 0) {
                    //OutputDebugString(L"Failed to open output file");
                    swr_free(&swr_ctx);
                    avcodec_free_context(&codec_ctx);
                    avformat_free_context(fmt_ctx);
                    return;
                }
            }
            //METADATA
            auto [artist, title] = parseArtistTitle(track);
            if (!artist.empty()) av_dict_set(&fmt_ctx->metadata, "artist", artist.c_str(), 0);
            if (!title.empty()) av_dict_set(&fmt_ctx->metadata, "title", title.c_str(), 0);

            if (avformat_write_header(fmt_ctx, nullptr) < 0) {
                //OutputDebugString(L"Failed to write header");
                swr_free(&swr_ctx);
                avcodec_free_context(&codec_ctx);
                if (fmt_ctx->pb) avio_closep(&fmt_ctx->pb);
                avformat_free_context(fmt_ctx);
                return;
            }

            frame = av_frame_alloc();
            if (!frame) {
                //OutputDebugString(L"Failed to alloc frame");
                swr_free(&swr_ctx);
                avcodec_free_context(&codec_ctx);
                if (fmt_ctx->pb) avio_closep(&fmt_ctx->pb);
                avformat_free_context(fmt_ctx);
                return;
            }

            frame->format = codec_ctx->sample_fmt;
            av_channel_layout_copy(&frame->ch_layout, &codec_ctx->ch_layout);
            frame->sample_rate = target_sample_rate;
            int codec_frame_size = codec_ctx->frame_size > 0 ? codec_ctx->frame_size : 8192;
            frame->nb_samples = codec_frame_size;

            if (av_frame_get_buffer(frame, 0) < 0) {
                //OutputDebugString(L"Failed to allocate frame buffer");
                av_frame_free(&frame);
                swr_free(&swr_ctx);
                avcodec_free_context(&codec_ctx);
                if (fmt_ctx->pb) avio_closep(&fmt_ctx->pb);
                avformat_free_context(fmt_ctx);
                return;
            }

            pkt = av_packet_alloc();
            if (!pkt) {
                av_frame_free(&frame);
                swr_free(&swr_ctx);
                avcodec_free_context(&codec_ctx);
                if (fmt_ctx->pb) avio_closep(&fmt_ctx->pb);
                avformat_free_context(fmt_ctx);
                return;
            }
            initialized = true;
        }

        else if (chunk.sample_rate != input_sample_rate || chunk.channels != input_channels) {
            continue;
        }

        // accumulate
        audio_fifo.insert(audio_fifo.end(), chunk.data.begin(), chunk.data.end());

        const int codec_frame_size = codec_ctx->frame_size > 0 ? codec_ctx->frame_size : 8192;
        const int out_channels = codec_ctx->ch_layout.nb_channels > 0 ? codec_ctx->ch_layout.nb_channels : nb_channels;
        int bytes_per_sample = av_get_bytes_per_sample(codec_ctx->sample_fmt);
        if (bytes_per_sample <= 0) bytes_per_sample = 2;

        const int in_samples_needed = static_cast<int>(av_rescale_rnd(
            codec_frame_size,
            (int64_t)input_sample_rate,
            (int64_t)target_sample_rate,
            AV_ROUND_UP));

        // выделяем один раз временный буфер для interleaved вывода
        std::vector<uint8_t> out_interleaved;
        out_interleaved.resize((size_t)codec_frame_size * out_channels * bytes_per_sample);
        uint8_t* out_ptrs[1] = { out_interleaved.data() };

        while (audio_fifo.size() >= (size_t)in_samples_needed * nb_channels) {
            const uint8_t* in_ptrs[1] = { reinterpret_cast<const uint8_t*>(audio_fifo.data()) };

            int converted = swr_convert(
                swr_ctx,
                out_ptrs,
                codec_frame_size,
                in_ptrs,
                in_samples_needed
            );

            if (converted < 0) {
                //OutputDebugString(L"Resampling error (chunked)\n");
                break;
            }

            if (av_frame_make_writable(frame) < 0) {
                //OutputDebugString(L"av_frame_make_writable failed\n");
                break;
            }

            size_t copy_bytes = (size_t)converted * out_channels * bytes_per_sample;
            memcpy(frame->data[0], out_interleaved.data(), copy_bytes);

            if (converted < codec_frame_size) {
                size_t pad_bytes = (size_t)(codec_frame_size - converted) * out_channels * bytes_per_sample;
                memset(frame->data[0] + copy_bytes, 0, pad_bytes);
            }

            frame->nb_samples = codec_frame_size;
            frame->pts = total_samples_written;

            int ret = avcodec_send_frame(codec_ctx, frame);
            if (ret < 0) {
                std::string msg = std::string("avcodec_send_frame failed (chunked)");
                //OutputDebugStringA(msg.c_str());
                break;
            }

            while (avcodec_receive_packet(codec_ctx, pkt) == 0) {
                av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
                pkt->stream_index = stream->index;
                av_interleaved_write_frame(fmt_ctx, pkt);
                av_packet_unref(pkt);
            }

            audio_fifo.erase(audio_fifo.begin(), audio_fifo.begin() + (size_t)in_samples_needed * nb_channels);
            total_samples_written += codec_frame_size;
        }
    }

    // tail
    if (initialized && !audio_fifo.empty()) {
        int remaining_input_samples = static_cast<int>(audio_fifo.size() / nb_channels);
        if (remaining_input_samples > 0) {
            const uint8_t* in_data[1] = { reinterpret_cast<const uint8_t*>(audio_fifo.data()) };
            int codec_frame_size = codec_ctx->frame_size > 0 ? codec_ctx->frame_size : 8192;
            int bytes_per_sample = av_get_bytes_per_sample(codec_ctx->sample_fmt);
            if (bytes_per_sample <= 0) bytes_per_sample = 2;

            std::vector<uint8_t> out_interleaved_tail((size_t)codec_frame_size * nb_channels * bytes_per_sample);
            uint8_t* out_ptrs_tail[1] = { out_interleaved_tail.data() };

            int converted = swr_convert(
                swr_ctx,
                out_ptrs_tail,
                codec_frame_size,
                in_data,
                remaining_input_samples
            );

            if (converted > 0) {
                if (av_frame_make_writable(frame) >= 0) {
                    size_t out_bytes = (size_t)converted * nb_channels * bytes_per_sample;
                    memcpy(frame->data[0], out_interleaved_tail.data(), out_bytes);
                    if (converted < codec_frame_size) {
                        memset(frame->data[0] + out_bytes, 0, (size_t)(codec_frame_size - converted) * nb_channels * bytes_per_sample);
                    }
                    frame->nb_samples = codec_frame_size;
                    frame->pts = total_samples_written;

                    int ret = avcodec_send_frame(codec_ctx, frame);
                    if (ret >= 0) {
                        while (avcodec_receive_packet(codec_ctx, pkt) == 0) {
                            av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
                            pkt->stream_index = stream->index;
                            av_interleaved_write_frame(fmt_ctx, pkt);
                            av_packet_unref(pkt);
                        }
                    }
                    total_samples_written += frame->nb_samples;
                }
            }

            swr_convert(swr_ctx, nullptr, 0, nullptr, 0);
        }
    }

    if (initialized) {
        avcodec_send_frame(codec_ctx, nullptr);
        while (avcodec_receive_packet(codec_ctx, pkt) == 0) {
            av_packet_rescale_ts(pkt, codec_ctx->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            av_interleaved_write_frame(fmt_ctx, pkt);
            av_packet_unref(pkt);
        }

        av_write_trailer(fmt_ctx);

        av_channel_layout_uninit(&codec_ctx->ch_layout);
        av_channel_layout_uninit(&frame->ch_layout);

        if (fmt_ctx->pb) avio_closep(&fmt_ctx->pb);
        avformat_free_context(fmt_ctx);
        avcodec_free_context(&codec_ctx);
        swr_free(&swr_ctx);
        av_frame_free(&frame);
        av_packet_free(&pkt);
    }

}

static std::vector<uint8_t> LoadRecordingArtwork(const std::string& track)
{
    const std::wstring path = FindCachedTrackArtwork(utf8_to_wstring(track));
    if (path.empty()) return {};

    std::lock_guard<std::mutex> lock(g_coverFileMutex);
    std::ifstream file(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto size = file.tellg();
    if (size < 8 || size > 8 * 1024 * 1024) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) return {};
    return bytes;
}

static bool RewriteRecordingMetadata(const RecordingFinalization& job, const std::vector<uint8_t>& cover)
{
    auto temp = job.path;
    temp += L".metadata.tmp";
    const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);

    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* packet = av_packet_alloc();
    bool written = false;

    do {
        if (!packet || avformat_open_input(&input, wstring_to_utf8(job.path.native()).c_str(), nullptr, nullptr) < 0 ||
            avformat_find_stream_info(input, nullptr) < 0) break;
        const int audioIndex = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (audioIndex < 0 || avformat_alloc_output_context2(&output, nullptr, job.flac ? "flac" : "mp3", nullptr) < 0 ||
            !output) break;
        const AVStream* source = input->streams[audioIndex];
        AVStream* audio = avformat_new_stream(output, nullptr);
        if (!audio || avcodec_parameters_copy(audio->codecpar, source->codecpar) < 0) break;
        audio->codecpar->codec_tag = 0;
        audio->time_base = source->time_base;

        AVStream* picture = nullptr;
        if (!cover.empty()) {
            const bool png = cover.size() >= 8 && cover[0] == 0x89 && cover[1] == 'P' &&
                cover[2] == 'N' && cover[3] == 'G';
            const bool jpeg = cover.size() >= 3 && cover[0] == 0xff && cover[1] == 0xd8 && cover[2] == 0xff;
            if (!png && !jpeg) break;

            picture = avformat_new_stream(output, nullptr);
            if (!picture) break;
            picture->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
            picture->codecpar->codec_id = png ? AV_CODEC_ID_PNG : AV_CODEC_ID_MJPEG;
            picture->codecpar->width = 400;
            picture->codecpar->height = 400;
            picture->codecpar->format = AV_PIX_FMT_NONE;
            picture->disposition = AV_DISPOSITION_ATTACHED_PIC;
            picture->time_base = AVRational{ 1, 1 };
        }

        av_dict_copy(&output->metadata, input->metadata, 0);
        const auto [artist, title] = parseArtistTitle(job.track);
        if (!artist.empty()) av_dict_set(&output->metadata, "artist", artist.c_str(), 0);
        if (!title.empty()) av_dict_set(&output->metadata, "title", title.c_str(), 0);
        if (avio_open(&output->pb, wstring_to_utf8(temp.native()).c_str(), AVIO_FLAG_WRITE) < 0 ||
            avformat_write_header(output, nullptr) < 0) break;

        if (picture) {
            if (av_new_packet(packet, static_cast<int>(cover.size())) < 0) break;
            std::memcpy(packet->data, cover.data(), cover.size());
            packet->stream_index = picture->index;
            packet->flags |= AV_PKT_FLAG_KEY;
            packet->pts = packet->dts = 0;
            const int result = av_interleaved_write_frame(output, packet);
            av_packet_unref(packet);
            if (result < 0) break;
        }

        int readResult;
        bool audioWritten = true;
        while ((readResult = av_read_frame(input, packet)) >= 0) {
            if (packet->stream_index == audioIndex) {
                packet->stream_index = audio->index;
                packet->pos = -1;
                av_packet_rescale_ts(packet, source->time_base, audio->time_base);
                audioWritten = av_interleaved_write_frame(output, packet) >= 0;
            }
            av_packet_unref(packet);
            if (!audioWritten) break;
        }
        written = audioWritten && readResult == AVERROR_EOF && av_write_trailer(output) >= 0;
    } while (false);

    av_packet_free(&packet);
    avformat_close_input(&input);
    if (output) {
        if (output->pb && avio_closep(&output->pb) < 0) written = false;
        avformat_free_context(output);
    }

    if (written && MoveFileExW(temp.c_str(), job.path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return false;
}

static void FinalizeRecording(const RecordingFinalization& job)
{
    const auto cover = LoadRecordingArtwork(job.track);
    if (!job.adoptedTrack && cover.empty()) return;

    bool saved = RewriteRecordingMetadata(job, cover);
    if (!saved && job.adoptedTrack && !cover.empty()) saved = RewriteRecordingMetadata(job, {});
    if (!saved) {
        LogToUI("Recording: could not add metadata or cover; keeping original audio.");
        return;
    }
    if (job.adoptedTrack && AllocateRecordingPath(job.track, {}, job.flac, job.path).empty()) {
        LogToUI("Recording: could not rename the file; keeping its original name.");
    }
}

static std::mutex g_finalization_mutex;
static std::condition_variable g_finalization_ready;
static std::queue<RecordingFinalization> g_recording_finalizations;
static std::thread g_finalization_thread;
static bool g_finalization_stopping = false;

static void QueueRecordingFinalization(RecordingFinalization job)
{
    {
        std::unique_lock<std::mutex> lock(g_finalization_mutex);
        if (!g_finalization_thread.joinable()) {
            try {
                g_finalization_thread = std::thread([] {
                    for (;;) {
                        RecordingFinalization next;
                        {
                            std::unique_lock<std::mutex> lock(g_finalization_mutex);
                            g_finalization_ready.wait(lock, [] {
                                return g_finalization_stopping || !g_recording_finalizations.empty();
                            });
                            if (g_recording_finalizations.empty()) return;
                            next = std::move(g_recording_finalizations.front());
                            g_recording_finalizations.pop();
                        }
                        FinalizeRecording(next);
                    }
                });
            }
            catch (const std::system_error&) {
                lock.unlock();
                FinalizeRecording(job);
                return;
            }
        }
        g_recording_finalizations.push(std::move(job));
    }
    g_finalization_ready.notify_one();
}

void FinishPendingRecordings()
{
    {
        std::lock_guard<std::mutex> lock(g_finalization_mutex);
        g_finalization_stopping = true;
    }
    g_finalization_ready.notify_one();
    if (g_finalization_thread.joinable()) g_finalization_thread.join();
    g_finalization_stopping = false;
}

void PushRecordingAudio(std::vector<float>&& audioData, int sampleRate, int channels,
    const char* streamUrl, unsigned long generation)
{
    if (audioData.empty() || sampleRate <= 0 || channels <= 0 || !streamUrl)
        return;

    constexpr size_t MAX_QUEUE_SIZE = 10;
    {
        std::lock_guard<std::mutex> lock(g_recording_mutex);
        if (!g_is_recording.load() || generation < g_recording_min_generation ||
            g_recording_stream_url != streamUrl || g_recording_queue.size() >= MAX_QUEUE_SIZE) return;
        g_recording_queue.push({ std::move(audioData), sampleRate, channels });
    }
    g_recording_ready.notify_one();
}
