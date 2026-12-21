// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include "broker.hpp"
#include <voicekit/server.hpp>
#include <algorithm>
#include <pwd.h>
#include <random>

namespace voicekit {
namespace {
using std::chrono_literals::operator""ms;
const std::map<std::string, int> priorities = {
    {"reminder", 0}, {"notification", 1}, {"controller", 2}, {"alert", 3}};
VoiceBusReply fail(const std::string& code) {
    return VoiceBusError(code, code);
}
VoiceBusReply ok(Json data) {
    return {true, "ok", "", std::move(data)};
}
BusRoles users(const Json& config) {
    auto& table = config.at("users");
    if (!table.is_object() || table.empty())
        throw std::invalid_argument("set users for device access");
    BusRoles result;
    for (auto& [name, value] : table.items()) {
        auto role = value.get<std::string>();
        if (role != "observer" && role != "wake_observer" && !priorities.count(role))
            throw std::invalid_argument("unknown role: " + role);
        passwd entry{}, *found = nullptr;
        char buffer[16384];
        if (getpwnam_r(name.c_str(), &entry, buffer, sizeof(buffer), &found) || !found ||
            !result.emplace(entry.pw_uid, role).second)
            throw std::invalid_argument("unknown or duplicate user: " + name);
    }
    return result;
}
}  // namespace

Broker::Broker(Device& d, BusRoles r, Sink s, std::function<Time()> clock)
    : device_(d), roles_(std::move(r)), send_(std::move(s)), clock_(std::move(clock)) {
    std::random_device random;
    session_ = std::to_string(random()) + "-" + std::to_string(random());
}
Json Broker::snapshot(const Peer& p) {
    auto state = device_.status();
    state["session_id"] = session_;
    state["role"] = p.role;
    if (p.role == "wake_observer")
        return {{"role", p.role}, {"session_id", session_}, {"wake_id", state.at("wake_id")}};
    state["cancel_by_turn"] = true;
    state["turn_id"] = active_ && (p.role == "observer" || active_->owner.id == p.id) ? active_->turn : 0;
    if (p.role != "controller" && p.role != "observer") {
        state["wake_id"] = 0;
        state.erase("azimuth");
        state.erase("wake_ack_playing");
    }
    return state;
}
VoiceBusReply Broker::connect(int fd, uint32_t uid) {
    if (!roles_.count(uid))
        return fail("forbidden");
    auto& role = roles_.at(uid);
    size_t count = 0;
    for (auto& [key, p] : peers_) {
        if (role == "controller" && p.role == role)
            return fail("busy");
        if (p.uid == uid)
            ++count;
    }
    if (role != "controller" && (peers_.size() >= VoiceBus::kMaxClients - 1 || count >= VoiceBus::kMaxClientsPerUid))
        return fail("busy");
    auto& p = peers_[fd];
    p = {next_peer_++, uid, role};
    return ok(snapshot(p));
}
void Broker::disconnect(int fd) {
    auto id = peers_.at(fd).id;
    peers_.erase(fd);
    queue_.erase(std::remove_if(queue_.begin(), queue_.end(), [id](auto& j) { return j.owner.id == id; }),
                queue_.end());
    if (active_ && active_->owner.id == id)
        interrupt();
}
void Broker::publish(const Event& e, const Speech* job) {
    for (auto& [fd, p] : peers_) {
        if (p.role == "wake_observer") {
            if (!job && e.name == "wake")
                send_(fd, e);
            continue;
        }
        if (job && job->owner.id != p.id && p.role != "observer")
            continue;
        if (!job && p.role != "controller" && p.role != "observer" && e.name != "hearing" &&
            e.name != "ready" && e.name != "shutdown")
            continue;
        if (e.name == "wake" && p.role == "controller" && active_ && active_->owner.id != p.id) {
            Event copy = e;
            copy.data["interrupted"] = false;
            send_(fd, copy);
        } else
            send_(fd, e);
    }
}
void Broker::finish(const Speech& j, const std::string& reason) {
    publish(
        {"turn.end", {{"turn_id", j.turn}, {"kind", "say"}, {"status", "interrupted"}, {"reason", reason}}},
        &j);
}
bool Broker::interrupt() {
    if (!active_ || active_->stopping)
        return false;
    active_->stopping = device_.cancel(active_->turn);
    return active_->stopping;
}

VoiceBusReply Broker::command(int fd, const VoiceBusCommand& cmd) {
    auto& p = peers_.at(fd);
    if (cmd.name == "status")
        return ok(snapshot(p));
    if (p.role == "observer" || p.role == "wake_observer")
        return fail("unsupported");
    const auto& a = cmd.args;
    bool control = p.role == "controller";
    if (cmd.name == "cancel") {
        if (a.contains("turn_id") && (!a.at("turn_id").is_number_unsigned() || a.at("turn_id") == 0))
            return fail("bad_request");
        uint64_t id = a.value("turn_id", uint64_t{0});
        if (a.value("session_id", session_) != session_)
            return ok({{"cancelled", false}});
        for (auto i = queue_.begin(); i != queue_.end(); ++i) {
            if (i->owner.id == p.id && i->turn == id) {
                finish(*i, "cancelled");
                queue_.erase(i);
                return ok({{"cancelled", true}});
            }
        }
        bool cancelled = active_ && active_->owner.id == p.id && (!id || active_->turn == id) && interrupt();
        return ok({{"cancelled", cancelled}});
    }
    auto state = device_.status();
    if (!state.value("ready", false))
        return fail("not_ready");
    if (cmd.name == "wake" && control) {
        device_.wake();
        return ok(Json::object());
    }
    if (cmd.name != "say")
        return fail("unsupported");
    auto text = a.value("text", "");
    if (text.empty() || text.size() > 4096 || text.find('\0') != std::string::npos)
        return fail("bad_request");
    if (control) {
        if (active_ || state.value("playing", false) || (!queue_.empty() && queue_.front().priority > 2)) {
            if (active_ && active_->priority < 2) {
                interrupt();
                background_after_ = clock_() + 600ms;
            }
            return fail("busy");
        }
        if (!device_.say(next_turn_, text))
            return fail("busy");
        active_ = Speech{p, next_turn_++, text, 2, {}};
        return ok({{"turn_id", active_->turn}, {"session_id", session_}});
    }
    auto level = a.value("priority", p.role == "reminder" ? "reminder" : "notification");
    if (!priorities.count(level) || (a.contains("ttl_ms") && !a.at("ttl_ms").is_number_integer()))
        return fail("bad_request");
    auto ttl = a.value("ttl_ms", int64_t{5000});
    if (ttl < 1 || ttl > 60000)
        return fail("bad_request");
    int priority = priorities.at(level);
    if (priority == 2 || priority > priorities.at(p.role))
        return fail("unsupported");
    if (queue_.size() >= (priority == 3 ? 32u : 31u) ||
        std::count_if(queue_.begin(), queue_.end(), [&](auto& j) { return j.owner.uid == p.uid; }) >= 8)
        return fail("busy");
    auto turn = next_turn_++;
    auto position =
        std::find_if(queue_.begin(), queue_.end(), [&](auto& j) { return j.priority < priority; });
    queue_.insert(position, Speech{p, turn, text, priority, clock_() + std::chrono::milliseconds(ttl)});
    if (active_ && priority == 3 && active_->priority < priority)
        interrupt();
    return ok({{"turn_id", turn}, {"queued", true}, {"session_id", session_}});
}
void Broker::tick() {
    auto now = clock_();
    for (auto& event : device_.drain()) {
        if (event.name == "wake" || (event.name == "hearing" && !event.data.value("ok", false))) {
            for (auto& job : queue_)
                finish(job, event.name);
            queue_.clear();
            background_after_ = now + 600ms;
        }
        if (event.name == "turn.start" || event.name == "turn.end" || event.name == "barge_in") {
            if (!active_ || event.data.value("turn_id", uint64_t{0}) != active_->turn)
                continue;
            publish(event, &*active_);
            if (event.name == "turn.end")
                active_.reset();
        } else
            publish(event);
    }
    for (auto i = queue_.begin(); i != queue_.end();) {
        if (i->expires <= now) {
            finish(*i, "expired");
            i = queue_.erase(i);
        } else
            ++i;
    }
    if (queue_.empty() || active_ || (now < background_after_ && queue_.front().priority < 3))
        return;
    auto state = device_.status();
    auto& j = queue_.front();
    if (state.value("wake_ack_playing", false) && j.priority < 3)
        return;
    if (state.value("ready", false) && !state.value("playing", false) && device_.say(j.turn, j.text)) {
        active_ = std::move(j);
        queue_.erase(queue_.begin());
    }
}

struct Server::Impl {
    VoiceBus bus;
    explicit Impl(Device& device, const Json& config)
        : bus(device, users(config), config.value("group", "")) {
        std::string error;
        if (!bus.Start(config.value("runtime", "/run/voicekit") + "/voice.sock", &error))
            throw std::runtime_error(error);
    }
};
Server::Server(Device& device, const Json& cfg) : impl_(std::make_unique<Impl>(device, cfg)) {}
Server::~Server() = default;
void Server::validate(const Json& config) {
    users(config);
}
}  // namespace voicekit
