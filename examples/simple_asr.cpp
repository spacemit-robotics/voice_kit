// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include <iostream>

int main(int argc, char** argv) try {
    if (argc < 2)
        return 2;
    voicekit::Engine asr("asr", {{"model", "sensevoice"}});
    for (int i = 1; i < argc; i++)
        std::cout << asr.recognize(voicekit::Audio::load(argv[i]).mono()) << "\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
