// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef SPACEMIT_VOICEKIT_CORE_HPP  // NOLINT(build/header_guard) - avoid collisions in public headers
#define SPACEMIT_VOICEKIT_CORE_HPP
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace voicekit {
using Json = nlohmann::json;

// Interleaved samples, normalized to [-1,1]. File I/O does not open an audio device.
struct Audio {
    std::vector<float> samples;
    int rate = 16000;
    int channels = 1;
    static Audio load(const std::string& path);
    void save(const std::string& path) const;
    // Borrow a seekable file descriptor. The caller retains ownership.
    static Audio loadFd(int fd);
    void saveFd(int fd) const;
    Audio mono() const;
};

std::vector<std::string> models(const std::string& module);
Json schema(const std::string& module, const std::string& model = {});
Json resolve(const std::string& module, const Json& options);
Json loadConfig(const std::string& path);
bool nativeAvailable();

#ifdef VK_NATIVE
// Each engine owns its model and mutable decoder state. Use one instance per concurrent stream.
class Engine {
public:
    explicit Engine(const std::string& module, const Json& options = Json::object());
    ~Engine();
    const Json& config() const;
    Json recognize(const Audio& audio);
    Audio synthesize(const std::string& text);
    Json detect(const Audio& audio);  // kws or vad
    float vadFrame(const float* samples, size_t count);
    void resetVad();
    Json speaker(const std::string& action, const std::string& name = {}, const Audio& audio = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif
}  // namespace voicekit

#endif  // SPACEMIT_VOICEKIT_CORE_HPP
