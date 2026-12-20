// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef BROKER_HPP
#define BROKER_HPP
#include "voice_bus.hpp"
#include <voicekit/session.hpp>
#include <chrono>
#include <functional>
#include <map>
#include <optional>

namespace voicekit {
// All methods run on the socket thread. A turn belongs to a connection,
// not a file descriptor (the kernel may reuse it as soon as a client leaves).
class Broker {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Sink = std::function<void(int, const Event&)>;
    Broker(Device& device, BusRoles roles, Sink send,
            std::function<Time()> clock = std::chrono::steady_clock::now);
    VoiceBusReply connect(int fd, uint32_t uid);
    void disconnect(int fd);
    VoiceBusReply command(int fd, const VoiceBusCommand& cmd);
    void tick();

private:
    struct Peer {
        uint64_t id;
        uint32_t uid;
        std::string role;
    };
    struct Speech {
        Peer owner;
        uint64_t turn;
        std::string text;
        int priority;
        Time expires;
        bool stopping = false;
    };
    Json snapshot(const Peer& peer);
    void publish(const Event& event, const Speech* job = nullptr);
    void finish(const Speech& job, const std::string& reason);
    bool interrupt();
    Device& device_;
    BusRoles roles_;
    Sink send_;
    std::function<Time()> clock_;
    std::map<int, Peer> peers_;
    std::vector<Speech> queue_;
    std::optional<Speech> active_;
    std::string session_;
    Time background_after_{};
    uint64_t next_peer_ = 1, next_turn_ = 1;
};
}  // namespace voicekit

#endif  // BROKER_HPP
