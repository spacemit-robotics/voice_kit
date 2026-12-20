// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include "wake_ack.hpp"
#include <unistd.h>
#include <cstdlib>
#include <iostream>

using voicekit::Audio;
using voicekit::Json;
using voicekit::detail::loadWakeAck;

int main() {
    char dir[] = "/tmp/voicekit-ack-XXXXXX";
    if (!mkdtemp(dir))
        return 1;
    auto file = std::string(dir) + "/clip.wav";
    auto reject = [](const Json& setting) {
        try {
            loadWakeAck({{"wake_ack", setting}});
        } catch (const std::exception&) {
            return;
        }
        throw std::runtime_error("accepted invalid wake_ack " + setting.dump());
    };
    if (!loadWakeAck(Json::object()).samples.empty())
        throw std::runtime_error("unexpected default wake sound");
    reject({{"file", file}});
    reject({{"file", "relative.wav"}});
    reject(true);
    reject(Json::object());
    Audio{{0.0f, 0.0f}, 16000, 1}.save(file);
    reject({{"file", file}});
    Audio{std::vector<float>(3 * 16000 + 1, 0.1f), 16000, 1}.save(file);
    reject({{"file", file}});
    Audio{{0.25f, 0.75f, 0.25f, 0.25f}, 16000, 2}.save(file);
    reject({{"file", file}, {"gain_db", 8}});
    reject({{"file", file}, {"gain_db", -45}});
    reject({{"file", file}, {"gain_db", false}});
    reject({{"file", file}, {"shell", "test"}});
    auto clip = loadWakeAck({{"wake_ack", {{"file", file}, {"gain_db", -6}}}});
    Audio padded{{0.5f}, 16000, 1};
    padded.samples.resize(16000);
    padded.save(file);
    if (loadWakeAck({{"wake_ack", {{"file", file}}}}).samples.size() != 641)
        throw std::runtime_error("trailing silence was not trimmed");
    std::filesystem::remove_all(dir);
    if (clip.channels != 1 || clip.rate != 16000 || clip.samples.size() != 2 ||
        std::abs(clip.samples.front() - 0.25f) > 0.002f)
        throw std::runtime_error("incorrect mono downmix or gain");
    std::cout << "wake_ack: OK\n";
}
