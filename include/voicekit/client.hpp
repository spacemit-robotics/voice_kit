// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef SPACEMIT_VOICEKIT_CLIENT_HPP  // NOLINT(build/header_guard) - avoid collisions in public headers
#define SPACEMIT_VOICEKIT_CLIENT_HPP

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace voicekit {

// One owner / reader per connection. Events may precede a command's reply.
// Destroy and reconnect on transport errors. Never automatically replay a command.
class DeviceClient {
public:
    explicit DeviceClient(const std::string& path = "/run/voicekit/voice.sock");
    ~DeviceClient();
    DeviceClient(const DeviceClient&) = delete;
    DeviceClient& operator=(const DeviceClient&) = delete;

    uint64_t send(const std::string& name, nlohmann::json args = nlohmann::json::object());
    nlohmann::json read(int timeout_ms = 2000);

private:
    int fd_ = -1;
    uint64_t next_id_ = 1;
    uint64_t seq_ = 0;
    bool hello_ = false;
    std::string buffer_;
};

// Dedicated, read-only connection. Callbacks run on the caller's thread, never in
// voicekitd. Return false to unsubscribe. Transport errors propagate to the caller.
void observeWakes(const std::function<bool(const nlohmann::json&)>& on_wake,
        const std::string& path = "/run/voicekit/voice.sock");

// Calls only api.sock. No dependency on a local sound card or model runtime.
class InferenceClient {
public:
    explicit InferenceClient(std::string path = "/run/voicekit/api.sock");
    nlohmann::json recognize(const std::string& file) const;
    nlohmann::json vad(const std::string& file) const;
    nlohmann::json kws(const std::vector<int16_t>& mono_16khz) const;
    nlohmann::json speaker(const std::string& action, const std::string& name = {},
                            const std::string& file = {}) const;
    nlohmann::json chat(const nlohmann::json& request) const;
    std::string synthesize(const nlohmann::json& request) const;  // Binary audio.
private:
    std::string path_;
};

}  // namespace voicekit

#endif  // SPACEMIT_VOICEKIT_CLIENT_HPP
