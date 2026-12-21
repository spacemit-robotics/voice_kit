/*
 * Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * 本机语音总线
 *
 * Unix 域套接字，每行一个 JSON。voicekit 把唤醒、收音、识别、对话轮次等事件按连接角色分发，
 * 并接收少量指令（say / cancel / wake / status）。协议见 README「设备协议 v1」。
 *
 * 事件按 seq 顺序、无缺口地送达；某个连接积压超过 kMaxQueuedBytes 时直接断开它，
 * 重连后从 hello 里的当前状态重新开始，不影响其他连接和音频线程。
 */

#ifndef VOICE_BUS_HPP
#define VOICE_BUS_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace voicekit {

struct VoiceBusReply {
    bool ok = true;
    std::string code = "ok";
    std::string message;
    nlohmann::json data = nlohmann::json::object();
};

VoiceBusReply VoiceBusError(const std::string& code, const std::string& message);

struct VoiceBusCommand {
    nlohmann::json id;  // 原样回带：字符串或非负整数
    std::string name;
    nlohmann::json args = nlohmann::json::object();
};

// 解析客户端发来的一行。失败时返回 false，*error 为 bad_request 回复；能读到的 id 仍写入 cmd->id。
bool ParseVoiceBusCommand(const std::string& line, VoiceBusCommand* cmd, VoiceBusReply* error);

// 以下编码结果都以 '\n' 结尾。stamp_ns 为 CLOCK_MONOTONIC（steady_clock）纳秒。
std::string EncodeVoiceBusEvent(
        uint64_t seq, int64_t stamp_ns, const std::string& name, const nlohmann::json& data);
std::string EncodeVoiceBusReply(const nlohmann::json& id, const VoiceBusReply& reply);

struct Device;
using BusRoles = std::map<uint32_t, std::string>;

class VoiceBus {
public:
    static constexpr int kProtocolVersion = 1;
    static constexpr size_t kMaxClients = 32;
    static constexpr size_t kMaxClientsPerUid = 8;
    static constexpr size_t kMaxLineBytes = 64 * 1024;
    static constexpr size_t kMaxQueuedBytes = 1024 * 1024;

    VoiceBus(Device& device, BusRoles roles, const std::string& group = {});
    ~VoiceBus();

    VoiceBus(const VoiceBus&) = delete;
    VoiceBus& operator=(const VoiceBus&) = delete;

    // 指定组时，新建目录 0750、套接字 0660。如果无法设置属组则启动失败。
    // 默认创建 0700 目录和 0600 套接字。
    // 路径上已有活着的总线、或者不是 socket 的文件时失败；残留的死 socket 会被删除后重建。
    bool Start(const std::string& socket_path, std::string* error);
    // 尽力把已排队的事件发出去后关闭所有连接，并删除自己创建的 socket 文件。
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace voicekit

#endif  // VOICE_BUS_HPP
