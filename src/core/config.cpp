// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>
#ifdef VK_NATIVE
#include <asr_service.h>
#include <curl/curl.h>
#include <kws_service.h>
#include <tts_service.h>
#include <vad_service.h>
#include <vp_service.h>
#endif

namespace voicekit {
namespace {
Json number(double min, double max, double value, bool integer = false) {
    Json p = {{"type", integer ? "integer" : "number"}, {"minimum", min}, {"maximum", max}};
    if (integer)
        p["default"] = static_cast<int>(value);
    else
        p["default"] = value;
    return p;
}
Json text(const std::string& value = "") {
    return {{"type", "string"}, {"default", value}};
}
Json choice(const std::vector<std::string>& choices) {
    Json p = text(choices.front());
    p["enum"] = choices;
    return p;
}
// Defaults are application policy. The SDK owns membership and ordering.
std::string preferredModel(const std::string& module) {
    if (module == "asr")
        return "sensevoice";
    if (module == "tts")
        return "matcha_zh_en";
    if (module == "vad")
        return "silero";
    if (module == "kws")
        return "xiaojin";
    if (module == "voiceprint")
        return "campplus";
    throw std::invalid_argument("unknown module: " + module);
}

#ifdef VK_NATIVE
// A new backend may ship with a provider that older VoiceKit builds did not know.
void providerDefault(Json& p, const std::string& provider) {
    auto& prop = p.at("provider");
    auto& values = prop.at("enum");
    if (std::find(values.begin(), values.end(), provider) == values.end())
        values.push_back(provider);
    prop["default"] = provider;
}

#if defined(VK_ASR_A100_CORES) || defined(VK_TTS_A100_CORES)
void corePreference(Json& props) {
    props["a100_cores"] = {
        {"type", "array"},
        {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", 7}}},
        {"uniqueItems", true},
        {"maxItems", 8},
        {"default", Json::array()},
        {"description", "Preferred K3 EP cores (0-7), e.g. 0-3,5 or auto. One thread per core."}};
}
#endif

template <typename Config>
void endpointOptions(Json& p, const Config& preset) {
    p.erase("model_dir");
    p["endpoint"] = text(preset.endpoint);
    p["server_model"] = text(preset.model);
    p["timeout"] = number(1, 3600, preset.timeout, true);
}
#endif
}  // namespace

std::vector<std::string> models(const std::string& module) {
#ifdef VK_NATIVE
    if (module == "asr")
        return SpacemiT::AsrConfig::AvailablePresets();
    if (module == "tts")
        return SpacemiT::TtsConfig::AvailablePresets();
    if (module == "vad")
        return SpacemiT::VadConfig::AvailablePresets();
    if (module == "kws")
        return SpacemiT::KwsConfig::AvailablePresets();
    if (module == "voiceprint")
        return SpacemiT::VpConfig::AvailablePresets();
    throw std::invalid_argument("unknown module: " + module);
#else
    preferredModel(module);  // Validate the module even without an SDK.
    return {};
#endif
}

Json schema(const std::string& module, const std::string& requested) {
    const auto names = models(module);
    auto model = requested.empty() ? preferredModel(module) : requested;
    if (nativeAvailable()) {
        if (names.empty())
            throw std::runtime_error("no Model Zoo presets registered for " + module);
        if (std::find(names.begin(), names.end(), model) == names.end()) {
            if (!requested.empty())
                throw std::invalid_argument("unsupported " + module + " model: " + model);
            model = names.front();
        }
    }
    Json p = {{"model", choice({model})}, {"model_dir", text()}};
    Json desc = {{"type", "object"},
                {"additionalProperties", false},
                {"title", module + "/" + model},
                {"x-native", nativeAvailable()},
                {"x-models", names}};
    if (module == "kws") {
        p["threads"] = number(1, 1, 1, true);
        p["keyword"] = text();
        p["threshold"] = number(0, 1, 0.3);
        p["holdoff_ms"] = number(0, 60000, 1000, true);
        p["partial_threshold"] = number(0, 1, 0);
#ifdef VK_NATIVE
        const auto preset = SpacemiT::KwsConfig::Preset(model);
        desc["x-input-channels"] = preset.num_channels;
        const int maxThreads = preset.backend == SpacemiT::KwsBackendType::CFSMN ? 1 : 64;
        p["threads"] = number(1, maxThreads, preset.num_threads, true);
        if (model != preferredModel(module)) {
            p["threshold"]["default"] = preset.threshold;
            p["holdoff_ms"]["default"] = preset.holdoff_ms;
            p["partial_threshold"]["default"] = preset.partial_threshold;
        }
#endif
    } else if (module == "vad") {
        p["threads"] = number(1, 64, 1, true);
        p["trigger_threshold"] = number(0, 1, 0.8);
        p["stop_threshold"] = number(0, 1, 0.65);
        p["min_silence_duration_ms"] = number(1, 5000, 500, true);
#ifdef VK_NATIVE
        const auto preset = SpacemiT::VadConfig::Preset(model);
        p["threads"]["default"] = preset.num_threads;
        if (model != preferredModel(module)) {
            p["trigger_threshold"]["default"] = preset.trigger_threshold;
            p["stop_threshold"]["default"] = preset.stop_threshold;
            p["min_silence_duration_ms"]["default"] = preset.min_silence_duration_ms;
        }
#endif
    } else if (module == "voiceprint") {
        p["threads"] = number(1, 64, 1, true);
        p["provider"] = choice({"cpu", "spacemit"});
        p["threshold"] = number(0, 1, 0.6);
        p["database"] = text();
#ifdef VK_NATIVE
        const auto preset = SpacemiT::VpConfig::Preset(model);
        p["threads"]["default"] = preset.num_threads;
        providerDefault(p, preset.provider);
        p["threshold"]["default"] = preset.threshold;
#endif
    } else if (module == "asr") {
        p["provider"] = choice({"spacemit", "cpu"});
#ifdef VK_NATIVE
        const auto preset = SpacemiT::AsrConfig::Preset(model);
        const auto& engine = preset.engine;
#else
        const auto& engine = model;
#endif
        if (engine == "sensevoice")
            p["language"] = choice({"auto", "zh", "en", "ja", "ko", "yue"});
#ifdef VK_NATIVE
        if (!preset.endpoint.empty()) {
            p.erase("provider");
            endpointOptions(p, preset);
            if (preset.engine == "gemma4-asr")
                p["task"] = choice({"transcribe", "translate"});
        } else {
            providerDefault(p, preset.provider);
#ifdef VK_ASR_THREADS
            p["threads"] = number(1, 64, preset.num_threads, true);
#endif
#ifdef VK_ASR_A100_CORES
            if (preset.SupportsA100Cores())
                corePreference(p);
#endif
        }
#endif
    } else if (module == "tts") {
        p["threads"] = number(1, 64, 2, true);
        p["provider"] = choice({"auto", "cpu", "spacemit"});
        p["speed"] = number(0.5, 2, 1);
#ifdef VK_NATIVE
        const auto preset = SpacemiT::TtsConfig::Preset(model);
        p["threads"]["default"] = preset.num_threads;
        providerDefault(p, preset.provider);
        p["speed"]["default"] = preset.speech_rate;
#ifdef VK_TTS_A100_CORES
        if (preset.SupportsA100Cores())
            corePreference(p);
#endif
        if (!preset.voice.empty() && preset.voice != "default")
            p["voice"] = text(preset.voice);
        if (preset.speaker_id != 0)
            p["speaker_id"] = number(0, 108, preset.speaker_id, true);
#ifdef VK_TTS_PROFILES
        if (preset.backend == SpacemiT::BackendType::MOSS_TTS_NANO ||
            preset.backend == SpacemiT::BackendType::COSYVOICE) {
            p["voice_profile"] = text();
            p["voice"] = text();
            p.erase("speed");
        }
#endif
#ifdef VK_TTS_ENDPOINT
        if (!preset.endpoint.empty()) {
            p = {{"model", choice({model})}};
            endpointOptions(p, preset);
        } else if (preset.backend == SpacemiT::BackendType::QWEN3_TTS) {
            p["voice_profile"] = text();
            p.erase("speed");
        }
#endif
#else
        // Client-only builds can still edit offline profiles, without advertising installed presets.
        if (model.find("kokoro") == 0) {
            p["threads"]["default"] = 4;
            p["voice"] = text(model == "kokoro_zh" ? "zf_001" : "af_heart");
        }
#endif
    }
    desc["properties"] = std::move(p);
    return desc;
}

Json resolve(const std::string& module, const Json& options) {
    if (!options.is_object())
        throw std::invalid_argument(module + " options must be an object");
    Json props = schema(module, options.value("model", "")).at("properties"), result = Json::object();
    for (auto& [k, v] : options.items())
        if (!props.contains(k))
            throw std::invalid_argument(module + " does not support " + k);
    for (auto& [k, p] : props.items()) {
        const Json& v = options.contains(k) ? options.at(k) : p.at("default");
        if ((p["type"] == "integer" && !v.is_number_integer()) ||
            (p["type"] == "string" &&
            (!v.is_string() || v.get_ref<const std::string&>().find('\0') != std::string::npos)) ||
            (p.contains("minimum") &&
            (!v.is_number() || !std::isfinite(v.get<double>()) || v < p["minimum"] || v > p["maximum"])) ||
            (p.contains("enum") && std::find(p["enum"].begin(), p["enum"].end(), v) == p["enum"].end()))
            throw std::invalid_argument("invalid " + module + "." + k + ", expected " + p.dump());
        result[k] = v;
    }
#ifdef VK_NATIVE
    if (result.contains("endpoint")) {
        const auto& url = result.at("endpoint").get_ref<const std::string&>();
        std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
        if ((url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) || !parsed ||
            curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
            throw std::invalid_argument("endpoint must be an HTTP(S) URL without credentials");
        const auto& name = result.at("server_model").get_ref<const std::string&>();
        if (name.find_first_of("\"\\") != std::string::npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 0x20; }))
            throw std::invalid_argument("invalid server_model");
    }
#endif
    if (result.contains("a100_cores")) {
        const auto& cores = result.at("a100_cores");
        if (!cores.is_array() || cores.size() > 8)
            throw std::invalid_argument("a100_cores must be an array of up to 8 core IDs");
        bool used[8] = {};
        for (const auto& core : cores) {
            if (!core.is_number_integer() || core < 0 || core > 7 || used[core.get<int>()])
                throw std::invalid_argument("a100_cores requires distinct integer IDs in 0..7");
            used[core.get<int>()] = true;
        }
        if (!cores.empty()) {
            if (result.at("provider") != "auto" && result.at("provider") != "spacemit")
                throw std::invalid_argument("a100_cores requires provider spacemit or auto");
            if (options.contains("threads") && result.at("threads") != cores.size())
                throw std::invalid_argument("threads must match the number of a100_cores");
            result["provider"] = "spacemit";
            result["threads"] = cores.size();
        }
    }
    if (module == "vad" && result["stop_threshold"] > result["trigger_threshold"])
        throw std::invalid_argument("stop_threshold exceeds trigger_threshold");
    if (!result.value("voice_profile", "").empty() && !result.value("voice", "").empty())
        throw std::invalid_argument("choose either voice or voice_profile");
    return result;
}
Json loadConfig(const std::string& path) {
    std::ifstream in(path);
    if (!in)
        throw std::runtime_error("cannot read " + path);
    auto cfg = Json::parse(in);
    if (!cfg.is_object())
        throw std::invalid_argument("expected configuration object");
    return cfg;
}
}  // namespace voicekit
