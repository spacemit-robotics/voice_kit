// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef TEST_DEVICE_HPP
#define TEST_DEVICE_HPP
#include <voicekit/session.hpp>
namespace voicekit {
class TestDevice : public Device {
public:
    uint64_t active = 0;
    std::vector<Event> events;
    bool complete = true, healthy = true;
    Json status() override {
        return {{"ready", healthy},
                {"hearing", healthy},
                {"playing", active != 0},
                {"turn_id", active},
                {"wake_id", 0}};
    }
    bool say(uint64_t id, const std::string& text) override {
        if (active)
            return false;
        active = id;
        events.push_back({"turn.start", {{"turn_id", id}, {"text", text}, {"kind", "say"}}});
        return true;
    }
    bool cancel(uint64_t id) override {
        if (!active || active != id)
            return false;
        finish("interrupted");
        return true;
    }
    void finish(const std::string& status = "completed") {
        events.push_back({"turn.end", {{"turn_id", active}, {"status", status}, {"kind", "say"}}});
        active = 0;
    }
    void wake() override {
        events.push_back({"wake", {{"source", "bus"}, {"wake_id", 1}, {"interrupted", active != 0}}});
        cancel(active);
    }
    std::vector<Event> drain() override {
        std::vector<Event> result;
        if (active && complete && events.empty())
            finish();
        result.swap(events);
        return result;
    }
};
}  // namespace voicekit

#endif  // TEST_DEVICE_HPP
