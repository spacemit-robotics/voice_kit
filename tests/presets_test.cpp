// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include <asr_service.h>
#include <kws_service.h>
#include <tts_service.h>
#include <vad_service.h>
#include <vp_service.h>
#include <algorithm>
#include <stdexcept>

namespace {
using voicekit::Json;

template <class Config>
void check(const std::string& module, const std::string& preferred) {
    const auto names = Config::AvailablePresets();
    if (voicekit::models(module) != names)
        throw std::runtime_error("SDK and VoiceKit disagree on " + module + " presets");
    if (!names.empty()) {
        const auto& expected = std::find(names.begin(), names.end(), preferred) != names.end()
                                    ? preferred
                                    : names.front();
        if (voicekit::resolve(module, Json::object()).at("model") != expected)
            throw std::runtime_error("unexpected default for " + module);
    }
    for (const auto& name : names) {
        const auto schema = voicekit::schema(module, name);
        const auto options = voicekit::resolve(module, {{"model", name}});
        if (schema.at("x-models") != names || options.at("model") != name ||
            voicekit::resolve(module, options) != options)
            throw std::runtime_error("preset does not round-trip: " + module + "/" + name);
        if (module == "kws" && schema.at("x-input-channels") != SpacemiT::KwsConfig::Preset(name).num_channels)
            throw std::runtime_error("wrong channel count for " + name);
        if (module == "asr") {
            const auto preset = SpacemiT::AsrConfig::Preset(name);
            if (!preset.endpoint.empty() &&
                (options.at("endpoint") != preset.endpoint || options.at("server_model") != preset.model ||
                options.at("timeout") != preset.timeout || options.contains("threads") ||
                options.contains("model_dir")))
                throw std::runtime_error("wrong server settings for " + name);
        }
    }
}
}  // namespace

int main() {
    check<SpacemiT::AsrConfig>("asr", "sensevoice");
    check<SpacemiT::TtsConfig>("tts", "matcha_zh_en");
    check<SpacemiT::VadConfig>("vad", "silero");
    check<SpacemiT::KwsConfig>("kws", "xiaojin");
    check<SpacemiT::VpConfig>("voiceprint", "campplus");
}
