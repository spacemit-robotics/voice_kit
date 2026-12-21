// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include <sndfile.h>
#include <stdexcept>

namespace voicekit {
namespace {
using File = std::unique_ptr<SNDFILE, decltype(&sf_close)>;
Audio decode(File f, const SF_INFO& info) {
    if (info.frames <= 0 || info.channels < 1 || info.channels > 32 ||
        info.frames > (128LL << 20) / static_cast<sf_count_t>(sizeof(float)) / info.channels)
        throw std::invalid_argument("invalid or oversized input (decoded limit 128 MiB)");
    Audio a{{}, info.samplerate, info.channels};
    a.samples.resize(info.channels * info.frames);
    if (sf_readf_float(f.get(), a.samples.data(), info.frames) != info.frames)
        throw std::runtime_error("truncated audio");
    return a;
}
void encode(const Audio& audio, const std::string& path, int fd) {
    const auto& samples = audio.samples;
    const int channels = audio.channels, rate = audio.rate;
    if (channels <= 0 || rate <= 0 || samples.empty() || samples.size() % channels)
        throw std::invalid_argument("invalid PCM shape");
    SF_INFO info{};
    info.channels = channels;
    info.samplerate = rate;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    File f(fd < 0 ? sf_open(path.c_str(), SFM_WRITE, &info) : sf_open_fd(fd, SFM_WRITE, &info, SF_FALSE),
            sf_close);
    if (!f)
        throw std::runtime_error("cannot write " + path);
    const sf_count_t frames = samples.size() / channels;
    if (sf_writef_float(f.get(), samples.data(), frames) != frames || sf_close(f.release()) != 0)
        throw std::runtime_error("WAV write failed");
}
}  // namespace
Audio Audio::load(const std::string& path) {
    SF_INFO info{};
    File f(sf_open(path.c_str(), SFM_READ, &info), sf_close);
    if (!f)
        throw std::runtime_error("cannot open " + path + ": " + sf_strerror(nullptr));
    return decode(std::move(f), info);
}
Audio Audio::loadFd(int fd) {
    SF_INFO info{};
    File f(sf_open_fd(fd, SFM_READ, &info, SF_FALSE), sf_close);
    if (!f)
        throw std::invalid_argument("invalid audio file");
    return decode(std::move(f), info);
}
void Audio::save(const std::string& path) const {
    encode(*this, path, -1);
}
void Audio::saveFd(int fd) const {
    if (fd < 0)
        throw std::invalid_argument("invalid output descriptor");
    encode(*this, {}, fd);
}
Audio Audio::mono() const {
    if (channels < 1 || samples.size() % channels)
        throw std::invalid_argument("invalid channel count");
    if (channels == 1)
        return *this;
    Audio out{{}, rate, 1};
    out.samples.resize(samples.size() / channels);
    for (size_t i = 0; i < samples.size(); ++i)
        out.samples[i / channels] += samples[i] / channels;
    return out;
}
}  // namespace voicekit
