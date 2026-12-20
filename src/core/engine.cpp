// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include <algorithm>
#include <filesystem>  // NOLINT(build/c++17) - VoiceKit requires C++17
#include <stdexcept>
#ifdef VK_NATIVE
#include <asr_service.h>
#include <tts_service.h>
#include <vad_service.h>
#include <vp_service.h>
#include "kws_config.hpp"
#endif

namespace voicekit {
#ifdef VK_NATIVE
struct Engine::Impl {
    // Blocking Recognize reports transport errors through OnError even when it returns a result.
    struct AsrStatus final : SpacemiT::AsrEngineCallback {
        std::string error;
        void OnError(std::shared_ptr<SpacemiT::RecognitionResult> result) override {
            error = result && !result->IsEmpty() ? result->GetText() : "ASR backend failed";
        }
    };
    Json options;
    std::shared_ptr<AsrStatus> asrStatus;
    std::unique_ptr<SpacemiT::AsrEngine> asr;
    std::unique_ptr<SpacemiT::TtsEngine> tts;
    std::unique_ptr<SpacemiT::VadEngine> vad;
    std::unique_ptr<SpacemiT::KwsEngine> kws;
    std::unique_ptr<SpacemiT::VpEngine> vp;
};
bool nativeAvailable() {
    return true;
}
namespace {
void check(const Audio& a, int channels = 1) {
    if (channels <= 0 || a.channels != channels || a.rate != 16000 || a.samples.empty() ||
        a.samples.size() % channels != 0)
        throw std::invalid_argument("expected nonempty 16 kHz PCM with " + std::to_string(channels) +
                                    " channel(s)");
}
template <typename Config>
void applyEndpoint(Config& cfg, const Json& options) {
    cfg.endpoint = options.at("endpoint").get<std::string>();
    cfg.model = options.at("server_model").get<std::string>();
    cfg.timeout = options.at("timeout");
}
template <typename E, typename Config>
void openEngine(std::unique_ptr<E>& engine, Config cfg, const Json& options) {
    auto dir = options.value("model_dir", "");
    if (!dir.empty())
        cfg.model_dir = dir;
    engine = std::make_unique<E>(cfg);
    if (!engine->IsInitialized())
        throw std::runtime_error("cannot initialize " + options.at("model").get<std::string>() +
                                (cfg.model_dir.empty() ? "" : " in " + cfg.model_dir));
}
}  // namespace
Engine::Engine(const std::string& module, const Json& opts) : impl_(std::make_unique<Impl>()) {
    const auto& o = impl_->options = resolve(module, opts);
    auto name = o["model"].get<std::string>();
    if (module == "asr") {
        auto cfg = SpacemiT::AsrConfig::Preset(name);
        if (o.contains("endpoint")) {
            applyEndpoint(cfg, o);
            cfg.task = o.value("task", cfg.task);
        } else {
            cfg.provider = o.at("provider").get<std::string>();
            cfg.language = o.value("language", cfg.language);
#ifdef VK_ASR_THREADS
            cfg.num_threads = o.at("threads");
#endif
#ifdef VK_ASR_A100_CORES
            if (o.contains("a100_cores"))
                cfg.a100_cores = o.at("a100_cores").get<std::vector<int>>();
#endif
        }
        openEngine(impl_->asr, cfg, o);
        impl_->asrStatus = std::make_shared<Impl::AsrStatus>();
        impl_->asr->SetCallback(impl_->asrStatus);
    } else if (module == "tts") {
        auto cfg = SpacemiT::TtsConfig::Preset(name);
#ifdef VK_TTS_ENDPOINT
        if (o.contains("endpoint"))
            applyEndpoint(cfg, o);
#endif
        cfg.num_threads = o.value("threads", cfg.num_threads);
        cfg.provider = o.value("provider", cfg.provider);
#ifdef VK_TTS_A100_CORES
        if (o.contains("a100_cores"))
            cfg.a100_cores = o.at("a100_cores").get<std::vector<int>>();
#endif
        if (o.contains("voice") && !o.at("voice").get_ref<const std::string&>().empty())
            cfg.voice = o.at("voice").get<std::string>();
#ifdef VK_TTS_PROFILES
        if (!o.value("voice_profile", "").empty()) {
            cfg.voice_profile_path = o.at("voice_profile").get<std::string>();
            cfg.voice.clear();
        }
#endif
        cfg.speaker_id = o.value("speaker_id", cfg.speaker_id);
        cfg.speech_rate = o.value("speed", cfg.speech_rate);
        openEngine(impl_->tts, cfg, o);
    } else if (module == "kws") {
        openEngine(impl_->kws, detail::kwsConfig(o), o);
    } else if (module == "vad") {
        auto cfg = SpacemiT::VadConfig::Preset(name);
        cfg.trigger_threshold = o["trigger_threshold"];
        cfg.stop_threshold = o["stop_threshold"];
        cfg.min_silence_duration_ms = o["min_silence_duration_ms"];
        cfg.num_threads = o["threads"];
        openEngine(impl_->vad, cfg, o);
    } else if (module == "voiceprint") {
        auto cfg = SpacemiT::VpConfig::Preset(name);
        cfg.num_threads = o["threads"];
        cfg.provider = o.value("provider", "cpu");
        cfg.threshold = o["threshold"];
        openEngine(impl_->vp, cfg, o);
        auto db = o.value("database", "");
        if (!db.empty() && std::filesystem::exists(db) && !impl_->vp->LoadDatabase(db))
            throw std::runtime_error("invalid voiceprint database");
    }
}
Json Engine::recognize(const Audio& a) {
    check(a);
    if (!impl_->asr)
        throw std::logic_error("requires asr");
    impl_->asrStatus->error.clear();
    auto r = impl_->asr->Recognize(a.samples, a.rate);
    if (!impl_->asrStatus->error.empty())
        throw std::runtime_error(impl_->asrStatus->error);
    if (!r)
        throw std::runtime_error("ASR failed");
    return {{"text", r->GetText()}, {"duration_ms", r->GetAudioDuration()}};
}
Audio Engine::synthesize(const std::string& text) {
    if (!impl_->tts)
        throw std::logic_error("requires tts");
    if (text.empty())
        throw std::invalid_argument("empty text");
    auto r = impl_->tts->Call(text);
    if (!r || !r->IsSuccess() || r->IsEmpty())
        throw std::runtime_error(r ? r->GetMessage() : "synthesis failed");
    int channels = 1;
#ifdef VK_TTS_CHANNELS
    channels = r->GetChannels();
#endif
    return {r->GetAudioFloat(), r->GetSampleRate(), channels};
}
void Engine::resetVad() {
    if (!impl_->vad)
        throw std::logic_error("requires vad");
    impl_->vad->Reset();
}
float Engine::vadFrame(const float* samples, size_t count) {
    if (!impl_->vad || !samples || count != 512)
        throw std::invalid_argument("VAD expects 512 samples");
    auto r = impl_->vad->Detect(samples, count, 16000);
    if (!r || !r->IsSuccess())
        throw std::runtime_error("VAD failed");
    return r->GetProbability();
}
Json Engine::detect(const Audio& a) {
    check(a, impl_->kws ? impl_->kws->GetConfig().num_channels : 1);
    if (impl_->kws) {
        auto r = impl_->kws->Detect(a.samples, a.rate);
        if (!r || !r->IsSuccess())
            throw std::runtime_error("KWS failed");
        return {{"detected", r->IsWakeWord()},
                {"keyword", r->GetKeyword()},
                {"score", r->GetScore()},
                {"timestamp_ms", r->GetTimestampMs()}};
    }
    resetVad();
    Json segments = Json::array();
    std::vector<float> frame(512);
    int64_t begin = -1, last = 0;
    auto finish = [&] {
        if (begin >= 0)
            segments.push_back({{"start_ms", begin}, {"end_ms", last}});
        begin = -1;
    };
    for (size_t i = 0; i < a.samples.size(); i += frame.size()) {
        auto n = std::min(frame.size(), a.samples.size() - i);
        std::copy_n(a.samples.data() + i, n, frame.data());
        std::fill(frame.begin() + n, frame.end(), 0.f);
        const auto probability = vadFrame(frame.data(), frame.size());
        if (begin < 0 && probability >= config()["trigger_threshold"].get<float>())
            begin = i / 16;
        if (begin >= 0 && probability >= config()["stop_threshold"].get<float>())
            last = (i + n) / 16;
        if (begin >= 0 &&
            static_cast<int64_t>((i + n) / 16) - last >= config()["min_silence_duration_ms"].get<int>())
            finish();
    }
    finish();
    return {{"segments", segments}};
}

Json Engine::speaker(const std::string& action, const std::string& name, const Audio& a) {
    if (!impl_->vp)
        throw std::logic_error("requires voiceprint");
    auto& vp = *impl_->vp;
    auto db = config().value("database", "");
    if (action == "list")
        return {{"speakers", vp.GetAllSpeakers()}};
    if (action != "identify" && name.empty())
        throw std::invalid_argument("speaker name required");
    if (action != "remove")
        check(a);
    if (action == "enroll" || action == "remove") {
        if (db.empty())
            throw std::invalid_argument("set --database to persist speakers");
        const bool ok = action == "enroll" ? vp.Register(name, a.samples, a.rate) : vp.RemoveSpeaker(name);
        if (!ok || !vp.SaveDatabase(db))
            throw std::runtime_error("cannot update voiceprint database");
        return {{"speaker", name}, {"action", action}};
    }
    if (action != "identify" && action != "verify")
        throw std::invalid_argument("invalid speaker action");
    auto r = action == "identify" ? vp.Identify(a.samples, a.rate) : vp.Verify(name, a.samples, a.rate);
    if (!r || !r->IsSuccess())
        throw std::runtime_error(r ? r->GetErrorMessage() : "voiceprint failed");
    return {{"speaker", r->GetName()},
            {"score", r->GetScore()},
            {"matched", action == "identify" ? r->IsIdentified() : r->IsVerified()}};
}
Engine::~Engine() = default;
const Json& Engine::config() const {
    return impl_->options;
}
#else
bool nativeAvailable() {
    return false;
}
#endif
}  // namespace voicekit
