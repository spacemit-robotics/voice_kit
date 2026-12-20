// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/session.hpp>
#include "aec_duplex_processor.hpp"
#include "hid_wake_listener.hpp"
#include "kws_wake_listener.hpp"
#include "../core/kws_config.hpp"
#include "wake_ack.hpp"
#include "wake_text_filter.hpp"
#include "speech_split.hpp"
#ifdef VK_DOA
#include "doa_runtime.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>

namespace voicekit {
namespace {
using std::chrono_literals::operator""ms;
int64_t nowNs() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}
AecDuplexProcessor::Config settings(const Json& a) {
    for (auto key : {"sample_rate", "input_device", "output_device", "capture_channels", "playback_channels",
                    "speech_channel", "reference_channel", "delay_ms", "echo_null_first_channel", "ns_level",
                    "asr_lead_ms", "asr_tail_ms"}) {
        if (a.contains(key) && (!a.at(key).is_number_integer() || a.at(key) < -1 || a.at(key) > 48000))
            throw std::invalid_argument(std::string("invalid audio integer: ") + key);
    }
    if (a.value("asr_lead_ms", 640) < 0 || a.value("asr_lead_ms", 640) > 640 ||
        a.value("asr_tail_ms", 5000) < 0 || a.value("asr_tail_ms", 5000) > 5000)
        throw std::invalid_argument("invalid ASR padding");
    AecDuplexProcessor::Config c;
    c.sample_rate = a.value("sample_rate", 16000);
    c.frames_per_buffer = c.sample_rate / 100;
    c.input_device = a.value("input_device", -1);
    c.output_device = a.value("output_device", -1);
    c.capture_channels = a.value("capture_channels", 1);
    c.playback_channels = a.value("playback_channels", 1);
    c.speech_channel = a.value("speech_channel", 1);
    c.reference_channel = a.value("reference_channel", 0);
    c.estimated_delay_ms = a.value("delay_ms", 50);
    c.echo_null = a.value("echo_null", false);
    c.echo_null_first_channel = a.value("echo_null_first_channel", 2);
    c.ns_enabled = a.value("noise_suppression", true);
    c.ns_level = a.value("ns_level", 1);
    c.agc_enabled = a.value("agc", false);
    c.fixed_gain_db = a.value("fixed_gain_db", 0.0f);
    c.reference_gain_db = a.value("reference_gain_db", 12.0f);
    c.playback_peak_dbfs = a.value("playback_peak_dbfs", 0.0f);
    if (c.fixed_gain_db < 0 || c.fixed_gain_db > 30 || c.reference_gain_db < -60 ||
        c.reference_gain_db > 60 || c.playback_peak_dbfs <= -40 || c.playback_peak_dbfs > 0 ||
        (c.echo_null &&
        (c.sample_rate != 16000 || c.echo_null_first_channel < 1 ||
            c.echo_null_first_channel > c.capture_channels - 2 || a.value("wake", "kws") != "kws")))
        throw std::invalid_argument("invalid echo null or gain settings");
    if ((c.sample_rate != 16000 && c.sample_rate != 48000) || c.speech_channel < 1 ||
        c.speech_channel > c.capture_channels || c.capture_channels > 64 || c.playback_channels < 1 ||
        c.playback_channels > 64 || c.reference_channel < 0 || c.reference_channel > c.capture_channels ||
        c.reference_channel == c.speech_channel || c.ns_level < 0 || c.ns_level > 3 ||
        c.estimated_delay_ms < 0 || c.estimated_delay_ms > 500)
        throw std::invalid_argument("invalid audio format, channel or AEC settings");
    return c;
}
std::vector<float> downsample(const float* data, size_t n, int rate) {
    if (rate == 16000)
        return {data, data + n};
    std::vector<float> out(n / 3);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = data[i * 3];
    return out;
}
struct AsrAudioPreprocessStats {
    float input_rms = 0.0f;
    float active_rms = 0.0f;
    float input_peak = 0.0f;
    float gain = 1.0f;
    float output_peak = 0.0f;
    size_t clipped_samples = 0;
};
AsrAudioPreprocessStats preprocessAsrAudio(std::vector<float>* samples) {
    AsrAudioPreprocessStats stats;
    if (!samples || samples->empty()) {
        return stats;
    }

    double sum_sq = 0.0;
    float peak = 0.0f;
    for (float sample : *samples) {
        if (!std::isfinite(sample)) {
            continue;
        }
        float abs_sample = std::abs(sample);
        peak = std::max(peak, abs_sample);
        sum_sq += static_cast<double>(sample) * sample;
    }
    stats.input_peak = peak;
    stats.input_rms = static_cast<float>(std::sqrt(sum_sq / samples->size()));

    const float active_threshold = std::max(0.006f, peak * 0.05f);
    double active_sum_sq = 0.0;
    size_t active_count = 0;
    for (float sample : *samples) {
        if (!std::isfinite(sample)) {
            continue;
        }
        if (std::abs(sample) >= active_threshold) {
            active_sum_sq += static_cast<double>(sample) * sample;
            active_count++;
        }
    }
    const size_t min_active_count = std::max<size_t>(1, samples->size() / 100);
    if (active_count >= min_active_count) {
        stats.active_rms = static_cast<float>(std::sqrt(active_sum_sq / active_count));
    } else {
        stats.active_rms = stats.input_rms;
    }

    constexpr float kTargetRms = 0.09f;
    constexpr float kPeakLimit = 0.88f;
    constexpr float kMaxGain = 6.0f;

    float desired_gain = 1.0f;
    if (stats.active_rms > 0.0001f && stats.active_rms < kTargetRms) {
        desired_gain = kTargetRms / stats.active_rms;
    }
    float peak_gain = (peak > 0.0001f) ? (kPeakLimit / peak) : kMaxGain;
    stats.gain = std::min({desired_gain, peak_gain, kMaxGain});
    if (stats.gain < 0.01f) {
        stats.gain = 1.0f;
    }

    float output_peak = 0.0f;
    for (float& sample : *samples) {
        if (!std::isfinite(sample)) {
            sample = 0.0f;
        }
        sample *= stats.gain;
        if (sample > kPeakLimit) {
            sample = kPeakLimit;
            stats.clipped_samples++;
        } else if (sample < -kPeakLimit) {
            sample = -kPeakLimit;
            stats.clipped_samples++;
        }
        output_peak = std::max(output_peak, std::abs(sample));
    }
    stats.output_peak = output_peak;
    return stats;
}

}  // namespace

namespace {
std::vector<std::string> wakePhrases(const Json& a, bool custom_detector) {
    auto phrases = defaultWakePhrases();
    auto keyword = a.value("kws", Json::object()).value("keyword", "");
    if (custom_detector && keyword.empty()) {
        if (a.contains("wake_aliases"))
            throw std::invalid_argument("set audio.kws.keyword when using custom wake aliases");
        return {};  // Strip the actual detector hit, without assuming the built-in vocabulary.
    }
    if (!keyword.empty() && (custom_detector || keyword != phrases.front().canonical))
        phrases = {{"custom", keyword, {}}};
    if (a.contains("wake_aliases"))
        phrases.front().asr_aliases = a.at("wake_aliases").get<std::vector<std::string>>();
    std::string err;
    if (!validateWakePhrases(phrases, &err))
        throw std::invalid_argument(err);
    return flattenWakePhrases(phrases);
}
Audio validateProfile(const Json& a, bool custom_detector) {
    const std::vector<std::string> keys = {
        "asr_lead_ms",
        "asr_tail_ms",
        "sample_rate",
        "input_device",
        "output_device",
        "capture_channels",
        "playback_channels",
        "speech_channel",
        "reference_channel",
        "delay_ms",
        "echo_null",
        "echo_null_first_channel",
        "ns_level",
        "noise_suppression",
        "agc",
        "fixed_gain_db",
        "reference_gain_db",
        "playback_peak_dbfs",
        "track_delay",
        "asr",
        "vad",
        "kws",
        "tts",
        "voiceprint",
        "wake",
        "wake_ack",
        "hid_device",
        "wake_aliases",
        "doa"};
    if (!a.is_object())
        throw std::invalid_argument("expected audio object");
    for (auto& [name, value] : a.items())
        if (std::find(keys.begin(), keys.end(), name) == keys.end())
            throw std::invalid_argument("unknown audio setting " + name);
    settings(a);
    wakePhrases(a, custom_detector);
    a.value("track_delay", false);
    for (auto m : {"asr", "tts", "vad"})
        resolve(m, a.value(m, Json::object()));
    if (custom_detector) {
        const auto options = a.value("kws", Json::object());
        if (a.value("wake", "kws") != "kws" || !options.is_object() ||
            (!options.empty() && (options.size() != 1 || !options.contains("keyword"))))
            throw std::invalid_argument("custom detector needs wake=kws and only accepts audio.kws.keyword");
    } else {
        const auto kws = detail::kwsConfig(resolve("kws", a.value("kws", Json::object())));
        if (kws.num_channels != 1)
            throw std::invalid_argument("audio.kws requires a mono preset after AEC");
    }
    if (a.contains("voiceprint"))
        resolve("voiceprint", a.at("voiceprint"));
    auto wake = a.value("wake", "kws");
    if (wake == "hid" && a.value("hid_device", "").empty())
        throw std::invalid_argument("set hid_device");
    if (wake != "kws" && wake != "hid")
        throw std::invalid_argument("wake must be kws or hid");
#ifndef VK_DOA
    if (a.contains("doa"))
        throw std::invalid_argument("DOA support is disabled");
#endif
    return detail::loadWakeAck(a);
}
}  // namespace

void VoiceSession::validate(const Json& a) {
    validateProfile(a, false);
}

struct VoiceSession::Impl {
    AecDuplexProcessor audio;
    Engine vad, asr, tts;
    std::unique_ptr<Engine> vp;
    std::unique_ptr<KeywordDetector> kws;
    std::atomic<bool> detector_failed{false};
    HidWakeListener hid;
#ifdef VK_DOA
    DoaRuntime doa;
#endif
    std::vector<float> ack;
    std::string detected_keyword;
    bool ack_active = false;
    size_t asr_lead, asr_tail;
    std::mutex mu;
    std::condition_variable signal;
    std::thread stt_thread, tts_thread;
    bool closed = false, interrupted = false, hearing = false;
    uint64_t turn = 0, generation = 0, pending_wake = 0;
    int64_t last_frame = 0, last_wake = 0;
    std::string text;
    std::vector<Event> events;
    struct Utterance {
        Audio audio;
        uint64_t generation = 0, wake = 0;
        int64_t start = 0;
        int voiced = 0;
        bool woke_inside = false;
        size_t lead = 0, tail = 0;
    } utterance;
    std::deque<Utterance> jobs;
    std::vector<float> input, history;
    int silence = 0;
    const std::vector<std::string> phrases;

    Impl(const Json& a, std::unique_ptr<KeywordDetector> detector, const Audio& clip)
        : audio(settings(a)),
            vad("vad", a.value("vad", Json::object())),
            asr("asr", a.value("asr", Json::object())),
            tts("tts", a.value("tts", Json::object())),
            kws(std::move(detector)),
            asr_lead((a.value("asr_lead_ms", 640) + 31) / 32 * 512),
            asr_tail((a.value("asr_tail_ms", 5000) + 31) / 32 * 512),
            phrases(wakePhrases(a, kws != nullptr)) {
        if (!clip.samples.empty())
            ack = audio.preparePlayback(clip.samples.data(), clip.samples.size(), clip.rate);
        if (!kws && a.value("wake", "kws") == "kws")
            kws = std::make_unique<KwsWakeListener>(
                detail::kwsConfig(resolve("kws", a.value("kws", Json::object()))));
        if (a.contains("voiceprint"))
            vp = std::make_unique<Engine>("voiceprint", a.at("voiceprint"));
    }
    void start(const Json& a) {
        std::string err;
        if (kws) {
            auto hit = [this](const std::string& keyword, float score) { wake("kws", keyword, score); };
            if (!kws->Start(hit, &err))
                throw std::runtime_error(err);
            audio.setEchoOnlyAudioCallback([this](const float* p, size_t n, int rate) {
                if (detector_failed)
                    return;
                try {
                    auto v = downsample(p, n, rate);
                    // Echo cancellation can go past full scale. One outlier must not
                    // reset a detector's entire streaming history.
                    for (float& sample : v)
                        sample = std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
                    kws->Feed(v.data(), v.size());
                } catch (...) {
                    detectorFailure();
                }
            });
        } else if (!hid.Start(a.value("hid_device", ""), [this] { wake("hid"); }, &err))
            throw std::runtime_error(err);
#ifdef VK_DOA
        if (a.contains("doa")) {
            auto s = settings(a);
            DoaRuntimeConfig d;
            d.capture_channels = s.capture_channels;
            d.speech_channel = s.speech_channel;
            d.sample_rate = s.sample_rate;
            d.pick = a.at("doa").at("pick").get<std::vector<int>>();
            d.positions_spec = a.at("doa").value("positions", "");
            if (!doa.Initialize(d, std::cerr))
                throw std::runtime_error("DOA setup failed");
            audio.setRawAudioCallback(
                [this](const float* p, size_t n, int ch, int) { doa.ProcessInterleaved(p, n, ch); });
        }
#endif
        audio.setAudioCallback([this](const float* p, size_t n, int rate) {
            try {
                auto samples = downsample(p, n, rate);
                input.insert(input.end(), samples.begin(), samples.end());
                while (input.size() >= 512) {
                    float prob = vad.vadFrame(input.data(), 512);
                    capture(prob);
                    input.erase(input.begin(), input.begin() + 512);
                }
            } catch (const std::exception& e) {
                input.clear();
                std::lock_guard<std::mutex> lock(mu);
                if (last_frame)
                    emit("error", {{"message", e.what()}});
                last_frame = 0;
            }
        });
        audio.setDelayTracking(a.value("track_delay", false), 40);
        if (!audio.initialize() || !audio.start())
            throw std::runtime_error("cannot start duplex audio");
        stt_thread = std::thread([this] { recognize(); });
        tts_thread = std::thread([this] { play(); });
    }
    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mu);
            closed = true;
            signal.notify_all();
        }
        audio.stop();
        if (kws)
            kws->Stop();
        hid.Stop();
        if (stt_thread.joinable())
            stt_thread.join();
        if (tts_thread.joinable())
            tts_thread.join();
    }

    // All event, turn and wake transitions are serialized. Never hold mu during inference.
    void emit(const std::string& name, Json data) {
        if (events.size() >= 512)
            events.erase(events.begin());
        events.push_back({name, std::move(data), nowNs()});
    }
    void interrupt(const char* by) {
        if (!turn || interrupted)
            return;
        interrupted = true;
        audio.clearPlayback();
        emit("barge_in", {{"by", by}, {"turn_id", turn}});
        signal.notify_all();
    }
    void clearAck() {
        if (ack_active && audio.isPlaying())
            audio.clearPlayback();
        ack_active = false;
    }
    void detectorFailure() {
        if (!detector_failed.exchange(true)) {
            std::lock_guard<std::mutex> lock(mu);
            emit("error", {{"message", "keyword detector failed"}});
        }
    }
    void wake(const std::string& source, const std::string& keyword = {}, float score = -1) {
        std::lock_guard<std::mutex> lock(mu);
        if (closed)
            return;
        pending_wake = ++generation;
        last_wake = nowNs();
        jobs.clear();
        // Never attach the device's own recent speech to a new wake.
        if (turn && !ack_active && audio.isPlaying()) {
            history.clear();
            utterance = {};
        }
        if (utterance.start) {
            utterance.generation = utterance.wake = generation;
            utterance.woke_inside = true;
            utterance.voiced = 0;
        }
        Json data = {{"source", source}, {"wake_id", generation}, {"interrupted", turn != 0}};
        detected_keyword.clear();
        if (source == "kws") {
            if (!keyword.empty() && keyword.size() <= 1024) {
                detected_keyword = keyword;
                data["keyword"] = keyword;
            }
            if (std::isfinite(score) && score >= 0)
                data["score"] = score;
        }
        emit("wake", std::move(data));
        interrupt("wake");
        clearAck();
        // A local cue has no turn ID and must never suppress concurrent microphone input.
        if (source != "bus" && !ack.empty()) {
            audio.enqueuePrepared(ack);
            ack_active = true;
        }
    }
    void capture(float prob) {
        std::lock_guard<std::mutex> lock(mu);
        last_frame = nowNs();
        if (last_frame - last_wake > 5000000000LL)
            pending_wake = 0;
        if (audio.isPlaying() && !ack_active && !interrupted && !utterance.start) {
            history.clear();
            return;
        }
        if (!utterance.start) {
            if (prob < vad.config()["trigger_threshold"].get<float>()) {
                history.insert(history.end(), input.begin(), input.begin() + 512);
                if (history.size() > 512 * 20)
                    history.erase(history.begin(), history.begin() + 512);
                return;
            }
            utterance.start = last_frame - 32000000;
            utterance.generation = generation;
            utterance.wake = pending_wake;
            utterance.lead = history.size();
            utterance.audio.samples.swap(history);
            silence = 0;
            emit("listening.start", {{"wake_id", utterance.wake}, {"speech_start_ns", utterance.start}});
        }
        auto& buf = utterance.audio.samples;
        buf.insert(buf.end(), input.begin(), input.begin() + 512);
        if (prob >= vad.config()["stop_threshold"].get<float>()) {
            silence = 0;
            ++utterance.voiced;
        } else
            silence += 32;
        if (silence < vad.config()["min_silence_duration_ms"].get<int>() && buf.size() < 16000 * 20)
            return;
        utterance.tail = silence * 16;
        Json end = {
            {"wake_id", utterance.wake}, {"duration_ms", buf.size() / 16}, {"enqueued", jobs.size() < 3}};
#ifdef VK_DOA
        SpacemitAudio::MultiSoundLocatorResult direction;
        if (doa.enabled() && doa.GetLatestValid(&direction))
            end["doa_deg"] = direction.azimuth_deg;
#endif
        emit("listening.end", std::move(end));
        if (utterance.voiced >= 2)
            pending_wake = 0;
        if (jobs.size() < 3) {
            jobs.push_back(std::move(utterance));
            signal.notify_all();
        } else
            emit("error", {{"message", "recognition backlog"}});
        utterance = {};
    }
    void recognize() {
        std::unique_lock<std::mutex> lock(mu);
        while (true) {
            signal.wait(lock, [&] { return closed || !jobs.empty(); });
            if (closed)
                return;
            auto u = std::move(jobs.front());
            jobs.pop_front();
            auto prefixes = phrases;
            if (u.wake && !detected_keyword.empty() &&
                std::find(prefixes.begin(), prefixes.end(), detected_keyword) == prefixes.end())
                prefixes.push_back(detected_keyword);
            lock.unlock();
            Json result = {{"speech_start_ns", u.start},
                            {"wake_id", u.wake},
                            {"speaker", ""},
                            {"dropped", true},
                            {"text", ""}};
            try {
                preprocessAsrAudio(&u.audio.samples);
                // VAD can wait longer to confirm an endpoint than the recognizer needs.
                // Preserve the full normalized utterance for optional voiceprint matching.
                Audio window;
                if (u.lead > asr_lead || u.tail > asr_tail) {
                    auto& samples = u.audio.samples;
                    window.samples.assign(samples.begin() + (u.lead - std::min(u.lead, asr_lead)),
                                            samples.end() - (u.tail - std::min(u.tail, asr_tail)));
                }
                auto raw =
                    asr.recognize(window.samples.empty() ? u.audio : window).at("text").get<std::string>();
                auto f =
                    u.wake ? filterWakeAsrText(raw, prefixes) : WakeAsrTextFilterResult{raw, "", false, false};
                result["raw_text"] = raw;
                result["text"] = f.text;
                result["dropped"] = f.text.empty() || f.drop ||
                                    (!f.changed && shouldDropUnmatchedWakeAsr(u.woke_inside, u.voiced));
                if (vp) {
                    auto match = vp->speaker("identify", "", u.audio);
                    if (match.value("matched", false))
                        result["speaker"] = match.at("speaker");
                }
            } catch (const std::exception& e) {
                result["error"] = e.what();
            }
            lock.lock();
            if (!closed && u.generation == generation)
                emit("asr.final", std::move(result));
        }
    }
    void play() {
        std::unique_lock<std::mutex> lock(mu);
        while (true) {
            signal.wait(lock, [&] { return closed || turn; });
            if (closed)
                return;
            auto chunks = splitSpeech(text);
            std::string error;
            for (const auto& chunk : chunks) {
                if (interrupted || closed)
                    break;
                lock.unlock();
                Audio pcm;
                try {
                    pcm = tts.synthesize(chunk).mono();
                } catch (const std::exception& e) {
                    error = e.what();
                }
                lock.lock();
                if (!error.empty() || closed || interrupted)
                    break;
                audio.enqueuePlayback(pcm.samples, pcm.rate);
            }
            while (!closed && !ack_active && audio.isPlaying())
                signal.wait_for(lock, 10ms);
            if (closed)
                return;
            emit("turn.end",
                {{"turn_id", turn},
                    {"kind", "say"},
                    {"status", interrupted ? "interrupted" : (error.empty() ? "completed" : "failed")},
                    {"error", error}});
            turn = 0;
        }
    }
    Json snapshot() {
        bool listening = false;
        try {
            listening = kws ? !detector_failed && kws->receiving(1000ms) : hid.running();
        } catch (...) {
            detectorFailure();
        }
        std::lock_guard<std::mutex> lock(mu);
        bool capture = audio.isRunning() && last_frame && nowNs() - last_frame < 1000000000;
        bool ok = capture && listening;
        if (ok != hearing) {
            hearing = ok;
            emit("hearing", {{"ok", ok}});
            if (ok)
                emit("ready", {{"ready", true}});
            else {
                ++generation;
                clearAck();
                pending_wake = 0;
                utterance = {};
                history.clear();
                jobs.clear();
            }
        }
        Json state = {{"hearing", ok},
                        {"ready", ok},
                        {"capture_ready", capture},
                        {"wake_ready", listening},
                        {"state", turn ? "speaking" : (utterance.start ? "listening" : "idle")},
                        {"playing", !ack_active && audio.isPlaying()},
                        {"wake_ack_playing", ack_active && audio.isPlaying()},
                        {"turn_id", turn},
                        {"wake_id", generation}};
#ifdef VK_DOA
        if (doa.enabled())
            state["azimuth"] = doa.GetAverageAzimuth();
#endif
        return state;
    }
};

VoiceSession::VoiceSession(const Json& a) : VoiceSession(a, nullptr) {}
VoiceSession::VoiceSession(const Json& a, std::unique_ptr<KeywordDetector> detector) {
    auto clip = validateProfile(a, detector != nullptr);
    impl_ = std::make_unique<Impl>(a, std::move(detector), clip);
    impl_->start(a);
}
VoiceSession::~VoiceSession() = default;
Json VoiceSession::status() {
    return impl_->snapshot();
}
bool VoiceSession::say(uint64_t turn, const std::string& text) {
    auto& p = *impl_;
    std::lock_guard<std::mutex> lock(p.mu);
    if (!turn || text.empty() || text.size() > 4096 || p.turn || p.closed)
        return false;
    p.clearAck();
    p.turn = turn;
    p.text = text;
    p.interrupted = false;
    p.emit("turn.start", {{"turn_id", turn}, {"kind", "say"}, {"text", text}});
    p.signal.notify_all();
    return true;
}
bool VoiceSession::cancel(uint64_t turn) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!turn || turn != impl_->turn)
        return false;
    impl_->interrupt("bus");
    return true;
}
void VoiceSession::wake() {
    impl_->wake("bus");
}
std::vector<Event> VoiceSession::drain() {
    impl_->snapshot();
    std::vector<Event> events;
    std::lock_guard<std::mutex> lock(impl_->mu);
    events.swap(impl_->events);
    return events;
}
}  // namespace voicekit
