#pragma once

#include <atomic>
#include <string>
#include <vector>

extern std::atomic<bool> g_is_recording;
extern std::atomic<bool> g_rec_semafor;

void StartRecording(const std::string& track, const std::wstring& stationName,
    const std::string& streamUrl, unsigned long generation);
void StopRecording();
void FinishPendingRecordings();
void UpdateRecordingTrack(const std::string& track, const std::string& streamUrl, unsigned long generation);
void PushRecordingAudio(std::vector<float>&& audioData, int sampleRate, int channels,
    const char* streamUrl, unsigned long generation);
