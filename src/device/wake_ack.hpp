// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef WAKE_ACK_HPP
#define WAKE_ACK_HPP
#include <voicekit/core.hpp>
#include <algorithm>
#include <cmath>
#include <filesystem>  // NOLINT(build/c++17) - VoiceKit requires C++17
#include <stdexcept>

namespace voicekit::detail {
// Only the local device profile may select a file. No file I/O on a wake event.
inline Audio loadWakeAck(const Json& audio) {
    if (!audio.contains("wake_ack"))
        return {};
    const auto& cfg = audio.at("wake_ack");
    if (!cfg.is_object() || !cfg.contains("file") || !cfg.at("file").is_string())
        throw std::invalid_argument("audio.wake_ack requires a file");
    for (const auto& [key, value] : cfg.items())
        if (key != "file" && key != "gain_db")
            throw std::invalid_argument("unknown audio.wake_ack setting " + key);
    const auto path = cfg.at("file").get<std::string>();
    if (path.find('\0') != std::string::npos || !std::filesystem::path(path).is_absolute() ||
        !std::filesystem::is_regular_file(path))
        throw std::invalid_argument("audio.wake_ack.file needs an existing absolute file path");
    if (cfg.contains("gain_db") && !cfg.at("gain_db").is_number())
        throw std::invalid_argument("audio.wake_ack.gain_db must be a number");
    const auto db = cfg.value("gain_db", 0.0);
    if (!std::isfinite(db) || db < -40 || db > 0)
        throw std::invalid_argument("audio.wake_ack.gain_db must be in [-40, 0]");
    auto clip = Audio::load(path).mono();
    if (clip.rate < 8000 || clip.rate > 48000 || clip.samples.size() > 3u * clip.rate)
        throw std::invalid_argument("audio.wake_ack requires an 8–48 kHz clip up to 3 seconds");
    const float gain = std::pow(10.0, db / 20.0);
    // Remove trailing digital silence but preserve 40 ms for the end of the sound.
    size_t end = 0;
    for (size_t i = 0; i < clip.samples.size(); ++i) {
        auto& v = clip.samples[i];
        if (!std::isfinite(v) || std::abs(v) > 1)
            throw std::invalid_argument("invalid audio.wake_ack samples");
        if (std::abs(v) > 1.0f / 32768)
            end = i + 1;
        v *= gain;
    }
    if (!end)
        throw std::invalid_argument("silent audio.wake_ack");
    clip.samples.resize(std::min(clip.samples.size(), end + clip.rate / 25));
    return clip;
}
}  // namespace voicekit::detail
#endif  // WAKE_ACK_HPP
