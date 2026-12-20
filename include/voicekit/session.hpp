// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef SPACEMIT_VOICEKIT_SESSION_HPP  // NOLINT(build/header_guard) - avoid collisions in public headers
#define SPACEMIT_VOICEKIT_SESSION_HPP
#include <voicekit/core.hpp>
#include <chrono>
#include <functional>

namespace voicekit {
struct Event {
    std::string name;
    Json data;
    int64_t stamp_ns = 0;  // clock_gettime(CLOCK_MONOTONIC); 0 means stamp at delivery
};

// One device per audio endpoint. Calls must not block on synthesis or recognition.
struct Device {
    virtual ~Device() = default;
    virtual Json status() = 0;
    virtual bool say(uint64_t turn, const std::string& text) = 0;
    virtual bool cancel(uint64_t turn) = 0;
    virtual void wake() = 0;
    virtual std::vector<Event> drain() = 0;
};

#ifdef VK_DEVICE
// Optional in-process replacement for the built-in streaming KWS detector.
// Feed receives borrowed mono 16 kHz float frames in [-1, 1] after echo cancellation. Do not
// block the audio thread. Report a hit once and keep receiving() thread-safe.
// Stop must join all callback producers, including after a failed Start.
class KeywordDetector {
public:
    using WakeCallback = std::function<void(const std::string& keyword, float score)>;
    virtual ~KeywordDetector() = default;
    virtual bool Start(WakeCallback on_hit, std::string* error) = 0;
    virtual void Feed(const float* samples, size_t count) = 0;
    virtual bool receiving(std::chrono::milliseconds timeout) const = 0;
    virtual void Stop() noexcept = 0;
};

// Starts capture on construction, releases it on destruction. Poll drain() regularly.
// Do not run a second instance or voicekitd against the same hardware.
class VoiceSession final : public Device {
public:
    explicit VoiceSession(const Json& audio = Json::object());
    VoiceSession(const Json& audio, std::unique_ptr<KeywordDetector> detector);
    ~VoiceSession() override;
    Json status() override;
    bool say(uint64_t turn, const std::string& text) override;
    bool cancel(uint64_t turn) override;
    void wake() override;
    std::vector<Event> drain() override;
    static void validate(const Json& audio);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif
}  // namespace voicekit

#endif  // SPACEMIT_VOICEKIT_SESSION_HPP
