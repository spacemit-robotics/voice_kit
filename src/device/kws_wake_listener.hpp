/*
 * Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef KWS_WAKE_LISTENER_HPP
#define KWS_WAKE_LISTENER_HPP

#include <voicekit/session.hpp>
#include <kws_service.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>

namespace voicekit {

// Wake source backed by the on-device KWS model (components/model_zoo/kws).
// The caller feeds 16 kHz mono audio; the callback runs on the engine's event
// thread once per detected keyword.
class KwsWakeListener final : public KeywordDetector {
public:
    explicit KwsWakeListener(SpacemiT::KwsConfig config);
    ~KwsWakeListener() override;

    KwsWakeListener(const KwsWakeListener&) = delete;
    KwsWakeListener& operator=(const KwsWakeListener&) = delete;

    bool Start(WakeCallback callback, std::string* error) override;
    // Audio is ignored until Start succeeds and after Stop.
    void Feed(const float* samples, size_t count) override;
    void Stop() noexcept override;

    bool receiving(std::chrono::milliseconds timeout) const override;

private:
    class EngineCallback;

    const SpacemiT::KwsConfig config_;
    mutable std::mutex mutex_;
    std::unique_ptr<SpacemiT::KwsEngine> engine_;
    bool running_ = false;
    std::chrono::steady_clock::time_point last_accepted_{};
};

}  // namespace voicekit

#endif  // KWS_WAKE_LISTENER_HPP
