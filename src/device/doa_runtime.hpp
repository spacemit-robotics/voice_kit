/*
 * Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DOA_RUNTIME_HPP
#define DOA_RUNTIME_HPP

#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "doa_service.h"

namespace voicekit {

struct DoaRuntimeConfig {
    int sample_rate = 16000;
    int capture_channels = 1;
    int speech_channel = 1;  // 1-based capture channel for VAD/ASR/AEC.
    float side_m = 0.063f;
    std::string positions_spec;
    std::vector<int> pick;  // 1-based capture channels feeding DOA mics.
    float azimuth_offset_deg = 0.0f;
    float max_avg_seconds = 3.0f;
    float confidence_threshold = 0.1f;
    float margin_threshold = 0.6f;
    float quality_threshold = 0.0f;
    float min_signal_rms = 0.003f;
    float closure_threshold_samples = 0.0f;
    float closure_threshold_fraction = 0.3f;
};

class DoaRuntime {
public:
    bool Initialize(const DoaRuntimeConfig& config, std::ostream& err);
    bool enabled() const { return locator_ != nullptr; }

    bool ProcessInterleaved(const float* interleaved, size_t frames,
                            int capture_channels);

    bool GetLatestValid(SpacemitAudio::MultiSoundLocatorResult* out) const;
    float GetAverageAzimuth() const;

private:
    int capture_channels_ = 0;
    int mic_count_ = 0;
    std::vector<int> pick_zero_based_;
    std::vector<float> selected_;
    std::unique_ptr<SpacemitAudio::MultiSoundLocator> locator_;

    mutable std::mutex result_mutex_;
    bool has_valid_result_ = false;
    SpacemitAudio::MultiSoundLocatorResult latest_valid_;
};

}  // namespace voicekit

#endif  // DOA_RUNTIME_HPP
