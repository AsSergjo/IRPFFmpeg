#pragma once

#include <cstddef>

inline constexpr float kLoudnessTargetLufs = -9.0f;
inline constexpr float kLoudnessMinGainDb = -12.0f;
inline constexpr float kLoudnessMaxGainDb = 8.0f;

struct FinalLimiterActivity {
    int softLimitedSamples = 0;
    int overLimitSamples = 0;
    float maxInputAbs = 0.0f;
};

void ResetRealtimeAudioDspState();
void AnalyzeLufsGainNormalizer(const float* buffer, size_t frames, int channels, int sample_rate);
void ApplyLufsGainNormalizer(float* buffer, size_t frames, int channels, int sample_rate,
    unsigned long playbackGeneration);
void RemoveDCOffset(float* buffer, size_t frames, int channels, int sample_rate);
void ProcessSpeechIntelligibilityCompressor(float* buffer, size_t frames, int channels, int sample_rate);
void ProcessDeepBass(float* buffer, size_t frames, int channels, int sample_rate, float amount);
void ProcessStereoWidth(float* buffer, size_t frames, int channels, float width);
void ProcessExciter(float* buffer, size_t frames, int channels, int sample_rate, float amount);
void ApplyLimiterGainRider(float* audio_data, int total_samples);
FinalLimiterActivity ApplyFinalLimiter(float* audio_data, int total_samples, float limit);
void ResetLimiterGainRider(bool postStatus = true);
void UpdateLimiterGainRider(const FinalLimiterActivity& activity, int total_samples,
    size_t frames, int sample_rate);
