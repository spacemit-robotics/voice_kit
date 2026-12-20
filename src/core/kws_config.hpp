// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef KWS_CONFIG_HPP
#define KWS_CONFIG_HPP

#include <kws_service.h>
#include <voicekit/core.hpp>

namespace voicekit::detail {
// Share the preset and overrides between file inference and the device wake listener.
inline SpacemiT::KwsConfig kwsConfig(const Json& options) {
    auto cfg = SpacemiT::KwsConfig::Preset(options.at("model").get<std::string>());
    cfg.num_threads = options.at("threads");
    cfg.threshold = options.at("threshold");
    cfg.holdoff_ms = options.at("holdoff_ms");
    cfg.partial_threshold = options.at("partial_threshold");
    const auto dir = options.at("model_dir").get<std::string>();
    if (!dir.empty())
        cfg.model_dir = dir;
    const auto word = options.at("keyword").get<std::string>();
    if (!word.empty())
        cfg = cfg.withKeyword(word);
    return cfg;
}
}  // namespace voicekit::detail

#endif  // KWS_CONFIG_HPP
