// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef SPACEMIT_VOICEKIT_SERVER_HPP  // NOLINT(build/header_guard) - avoid collisions in public headers
#define SPACEMIT_VOICEKIT_SERVER_HPP
#include <voicekit/session.hpp>

namespace voicekit {
// Owns the Unix device socket and dispatch thread. The caller owns the Device
// and must keep it alive until after the server is destroyed.
class Server {
public:
    Server(Device& device, const Json& config);
    ~Server();
    static void validate(const Json& config);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace voicekit

#endif  // SPACEMIT_VOICEKIT_SERVER_HPP
