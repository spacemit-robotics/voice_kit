// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include "../core/file_lock.hpp"
#include <iostream>
#include <map>

namespace {
using voicekit::Audio;
using voicekit::Engine;
using voicekit::FileLock;
using voicekit::Json;

// Owned by a single worker in the API process. Device streaming has separate
// decoder state. Only the trusted startup configuration supplies model paths.
struct Models {
    Json profiles;
    FileLock lock;
    std::map<std::string, std::unique_ptr<Engine>> engines;
    std::string reply;

    explicit Models(const char* config) : profiles(Json::parse(config)) {}

    Json run(const Json& request, int fd) {
        const auto module = request.at("module").get<std::string>();
        const auto& profile = profiles.at(module);
        Audio input;
        if (module != "tts" && fd >= 0)
            input = Audio::loadFd(fd);
        auto& engine = engines[module];
        if (!engine) {
            if (module == "voiceprint" && lock.fd < 0)
                lock.acquire(profile.at("database").get<std::string>());
            engine = std::make_unique<Engine>(module, profile);
        }
        if (module == "asr")
            return engine->recognize(input);
        if (module == "tts") {
            auto audio = engine->synthesize(request.at("text"));
            audio.saveFd(fd);
            return {{"rate", audio.rate}};
        }
        if (module == "voiceprint") {
            try {
                return engine->speaker(request.at("action"), request.value("name", ""), input);
            } catch (...) {
                // A failed database write must not leave an in-memory enrollment.
                engine.reset();
                throw;
            }
        }
        return engine->detect(input);
    }
};
}  // namespace

// Private ABI for api.py. ctypes copies the borrowed response before the
// next call. The descriptor is an anonymous audio file, never a client path.
extern "C" void* vk_open(const char* config) noexcept {
    try {
        return new Models(config);
    } catch (...) {
        return nullptr;
    }
}
extern "C" void vk_close(void* models) noexcept {
    delete static_cast<Models*>(models);
}
extern "C" const char* vk_run(void* models, const char* request, int fd) noexcept {
    try {
        auto& m = *static_cast<Models*>(models);
        m.reply = m.run(voicekit::Json::parse(request), fd).dump();
        return m.reply.c_str();
    } catch (const std::invalid_argument&) {
        return "";
    } catch (const std::exception& e) {
        std::cerr << "VoiceKit inference: " << e.what() << '\n';
    } catch (...) {
    }
    return nullptr;
}
