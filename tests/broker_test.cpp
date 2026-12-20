// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include "broker.hpp"
#include "test_device.hpp"
#include <stdexcept>
using voicekit::Broker;
using voicekit::Event;
using voicekit::TestDevice;
using std::chrono_literals::operator""ms;
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("broker contract failed");
}
int main() {
    struct CueDevice : TestDevice {
        bool cue = false;
        voicekit::Json status() override {
            auto state = TestDevice::status();
            state["wake_ack_playing"] = cue;
            return state;
        }
    } d;
    d.complete = false;
    std::map<int, std::vector<Event>> log;
    Broker::Time now{};
    Broker broker(
        d,
        {{1, "controller"},
        {2, "observer"},
        {3, "notification"},
        {4, "alert"},
        {5, "reminder"},
        {6, "notification"},
        {7, "notification"},
        {8, "notification"},
        {9, "controller"},
        {10, "wake_observer"}},
        [&](int fd, const Event& e) { log[fd].push_back(e); }, [&] { return now; });
    auto say = [&](int fd, std::string priority, int ttl = 5000) {
        return broker.command(fd, {1, "say", {{"text", "speech"}, {"priority", priority}, {"ttl_ms", ttl}}});
    };
    auto cancel = [&](int fd, uint64_t turn) {
        return broker.command(fd, {1, "cancel", {{"turn_id", turn}}}).data.at("cancelled").get<bool>();
    };
    require(!broker.connect(100, 100).ok);
    for (int i = 1; i <= 8; i++)
        require(broker.connect(i, i).ok);
    require(broker.connect(9, 9).code == "busy");
    auto observer = broker.connect(10, 10);
    require(observer.ok && observer.data.at("role") == "wake_observer" &&
            !observer.data.contains("turn_id") && !observer.data.contains("azimuth"));
    require(!broker.command(10, {1, "wake", {}}).ok && !broker.command(10, {2, "cancel", {}}).ok &&
            !say(10, "alert").ok);
    require(!say(2, "reminder").ok && !say(3, "alert").ok && !say(5, "notification").ok);
    require(!say(3, "notification", 0).ok);
    auto first = say(1, "dialogue").data.at("turn_id").get<uint64_t>();
    broker.tick();
    require(log[3].empty() && !cancel(3, first));
    require(say(3, "notification", 15).ok);
    auto second = say(5, "reminder");
    require(!cancel(3, second.data.at("turn_id")));
    require(cancel(5, second.data.at("turn_id")));
    now += 16ms;
    broker.tick();
    require(log[3].back().data.at("reason") == "expired" && d.active == first);
    auto urgent = say(4, "alert");
    broker.tick();
    broker.tick();
    require(d.active == urgent.data.at("turn_id") && log[1].back().data.at("status") == "interrupted");
    d.finish();
    broker.tick();
    auto notif = say(3, "notification");
    broker.tick();
    broker.tick();
    require(d.active == notif.data.at("turn_id") && log[1].back().data.at("turn_id") == first);
    require(say(5, "reminder").ok && say(1, "dialogue").code == "busy");
    broker.tick();
    require(!d.active);
    now += 300ms;
    require(say(1, "dialogue").ok);
    d.wake();
    broker.tick();
    require(!d.active && log[5].back().data.at("reason") == "wake");
    auto seen = log[3].size();
    d.events.push_back({"asr.final", {{"text", "private"}}});
    broker.tick();
    require(log[3].size() == seen && log[1].back().name == "asr.final");
    require(log[10].size() == 1 && log[10].front().name == "wake");
    d.events.push_back({"wake", {{"source", "kws"}, {"wake_id", 2}, {"keyword", "hello"}, {"score", 0.84}}});
    broker.tick();
    require(log[10].size() == 2 && log[10].back().data == log[1].back().data &&
            log[10].back().data.at("keyword") == "hello" && log[3].size() == seen);
    d.healthy = false;
    require(say(1, "dialogue").code == "not_ready");
    d.healthy = true;
    require(say(1, "dialogue").ok);
    broker.disconnect(1);
    require(broker.connect(1, 1).ok);
    broker.tick();
    require(log[1].back().name == "wake" && !d.active);
    // Even past the background quiet period, notifications must wait for the cue.
    // Dialogue and alerts are allowed to preempt it.
    now += 1000ms;
    d.cue = true;
    auto queued = say(3, "notification");
    broker.tick();
    require(queued.ok && !d.active && cancel(3, queued.data.at("turn_id")));
    auto dialogue = say(1, "dialogue");
    require(dialogue.ok && d.active == dialogue.data.at("turn_id"));
    d.finish();
    broker.tick();
    for (int i = 0; i < 31; i++)
        require(say((i < 8 ? 3 : 5 + i / 8), "notification").ok);
    require(!say(5, "reminder").ok && say(4, "alert").ok);
    broker.tick();
    require(d.active != 0);
    return 0;
}
