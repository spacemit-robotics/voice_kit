// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/session.hpp>
#include <audio_duplex.hpp>
#include <algorithm>
#include <atomic>
#include <iostream>
#include <thread>

// Replace only the hardware callback at link time in this test executable.
// Run the real AEC, streaming KWS, VAD, ASR and TTS on the target.
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;
namespace {
std::vector<float> recording;
std::atomic<bool> rendered{false};
std::atomic<bool> paused{false};

// Inject one hit shortly before the user starts speaking and another during TTS.
// Use the same duplex input, recognition and playback as the built-in detector.
class ReplayDetector final : public voicekit::KeywordDetector {
public:
    bool Start(WakeCallback cb, std::string*) override {
        hit = std::move(cb);
        return true;
    }
    void Feed(const float*, size_t count) override {
        samples += count;
        // User speech in the reference sample starts 700 ms after the leading pad.
        if (samples >= 16000 + 600 * 16 && fire.exchange(false))
            hit("test keyword", 0.875f);
    }
    bool receiving(std::chrono::milliseconds) const override { return samples > 0; }
    void Stop() noexcept override { hit = {}; }
    std::atomic<bool> fire{true};

private:
    WakeCallback hit;
    std::atomic<size_t> samples{0};
};
}  // namespace
namespace SpacemitAudio {
struct AudioDuplex::Impl {
    CallbackEx callback;
    std::atomic<bool> running{false};
    std::thread thread;
};
AudioDuplex::AudioDuplex(int, int) : impl_(std::make_unique<Impl>()) {}
AudioDuplex::~AudioDuplex() {
    Stop();
}
void AudioDuplex::SetCallbackEx(CallbackEx cb) {
    impl_->callback = std::move(cb);
}
bool AudioDuplex::Start(int rate, int in, int out, int frames) {
    if (rate != 16000 || in != 1 || out != 1 || frames != 160)
        return false;
    impl_->running = true;
    impl_->thread = std::thread([this] {
        size_t pos = 0;
        auto next = std::chrono::steady_clock::now();
        while (impl_->running) {
            if (!paused) {
                float input[160]{}, output[160]{};
                auto n = std::min<size_t>(160, recording.size() - pos);
                std::copy_n(recording.data() + pos, n, input);
                pos += n;
                impl_->callback(input, output, 160, 1, 1);
                for (float x : output)
                    if (std::abs(x) > 0.01f)  // Exclude the idle dither.
                        rendered = true;
            }
            next += 10ms;
            std::this_thread::sleep_until(next);
        }
    });
    return true;
}
void AudioDuplex::Stop() {
    impl_->running = false;
    if (impl_->thread.joinable())
        impl_->thread.join();
}
void AudioDuplex::Close() {
    Stop();
}
uint64_t AudioDuplex::GetXrunCount() const {
    return 0;
}
double AudioDuplex::GetLoopDelaySeconds() const {
    return 0.05;
}
}  // namespace SpacemitAudio

int main(int argc, char** argv) try {
    const bool injected = argc == 6 && std::string(argv[5]) == "--inject";
    const bool split = argc == 6 && std::string(argv[5]) == "--split";
    if (argc < 4 || (argc > 5 && !injected && !split))
        return 2;
    if (injected)
        recording.resize(16000);
    for (int i = injected ? 2 : 1; i <= 2; ++i) {
        auto clip = voicekit::Audio::load(argv[i]);
        if (clip.rate != 16000 || clip.channels != 1)
            return 2;
        recording.insert(recording.end(), clip.samples.begin(), clip.samples.end());
    }
    auto cfg = argc >= 5 ? voicekit::loadConfig(argv[4]) : voicekit::Json::object();
    const bool ack = cfg.contains("wake_ack");
    auto detector = injected ? std::make_unique<ReplayDetector>() : nullptr;
    auto* probe = detector.get();
    if (!injected)
        cfg["kws"]["model_dir"] = argv[3];
    voicekit::VoiceSession session(cfg, std::move(detector));
    bool wake = false, heard = false, played = false, interrupted = false, lost = false, received = false;
    bool overlap = false, barged = false, retriggered = false;
    auto deadline = std::chrono::steady_clock::now() + 55s;
    while (std::chrono::steady_clock::now() < deadline) {
        for (auto& e : session.drain()) {
            std::cout << e.name << " " << e.data << std::endl;
            if (e.name == "wake" && e.data.at("source") == "kws") {
                if (e.data.at("keyword").get<std::string>().empty() || !e.data.at("score").is_number())
                    return 7;
                if (injected && (e.data.at("keyword") != "test keyword" || e.data.at("score") != 0.875))
                    return 8;
                if (session.status().at("wake_ack_playing") != ack || session.cancel(0))
                    return 9;
                wake = true;
            }
            if (e.name == "listening.start" && session.status().at("wake_ack_playing") == true)
                overlap = true;
            if (e.name == "barge_in" && e.data.at("turn_id") == 2 && e.data.at("by") == "wake")
                barged = true;
            if (e.name == "asr.final" && !e.data.at("dropped").get<bool>() && !received) {
                if (split && e.data.at("wake_id") != 1)
                    return 12;  // A wake-only utterance must not consume the next command.
                if (e.data.at("wake_id") != (injected || split ? 1 : 0))
                    continue;
                received = true;
                heard = e.data.at("text") == "开放时间早上9点至下午5点。";
                if (ack != rendered.exchange(false) || (ack && injected && !overlap))
                    return 10;
                if (!session.say(1, "你好。"))
                    return 3;
            }
            if (e.name == "turn.end" && e.data.at("turn_id") == 1) {
                played = e.data.at("status") == "completed" && rendered;
                if (!session.say(2, "测试取消。") || (!injected && !session.cancel(2)))
                    return 4;
            }
            if (e.name == "turn.end" && e.data.at("turn_id") == 2) {
                interrupted = e.data.at("status") == "interrupted" && (!injected || barged);
                paused = true;
            }
            if (e.name == "hearing" && interrupted) {
                if (!e.data.at("ok").get<bool>()) {
                    lost = true;
                    paused = false;
                } else if (lost) {
                    session.wake();
                    if (session.status().at("wake_ack_playing") == true)
                        return 11;
                    std::cout << "PROOF ack=" << ack << " overlap=" << overlap << " barge_in=" << barged
                            << " heard=" << heard << " tts=" << played << std::endl;
                    return wake && heard && played ? 0 : 5;
                }
            }
        }
        if (probe && played && !retriggered && session.status().at("playing") == true) {
            probe->fire = true;
            retriggered = true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return 6;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
