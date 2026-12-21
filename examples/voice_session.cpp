// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/session.hpp>
#include <csignal>
#include <iostream>
#include <thread>

namespace {
volatile sig_atomic_t done = 0;
void stop(int) {
    done = 1;
}
}  // namespace
int main(int argc, char** argv) try {
    if (argc != 2)
        return 2;
    std::signal(SIGINT, stop);
    voicekit::VoiceSession session(voicekit::loadConfig(argv[1]).at("audio"));
    uint64_t turn = 0;
    while (!done) {
        for (auto& event : session.drain()) {
            std::cout << event.name << " " << event.data << std::endl;
            if (event.name == "ready")
                session.say(++turn, "语音已就绪。");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
