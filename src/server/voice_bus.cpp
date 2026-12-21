/*
 * Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "voice_bus.hpp"
#include "broker.hpp"

#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <exception>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS: SO_NOSIGPIPE is set on each socket instead
#endif

namespace voicekit {

using json = nlohmann::json;

namespace {

void logLine(const std::string& message) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::tm local {};
    localtime_r(&seconds, &local);
    std::ostringstream line;
    line << "[" << std::setfill('0') << std::setw(2) << local.tm_hour << ":" << std::setw(2) << local.tm_min
        << ":" << std::setw(2) << local.tm_sec << "." << std::setw(3) << ms.count() << "] [Bus] " << message
        << "\n";
    std::cerr << line.str();
}

int64_t monotonicNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool setNonBlockingCloexec(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

void disableSigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
    (void)fd;
#endif
}

bool fillAddress(const std::string& path, sockaddr_un* addr) {
    std::memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr->sun_path)) return false;
    std::memcpy(addr->sun_path, path.c_str(), path.size() + 1);
    return true;
}

// 只在新建时设权限：没有组 0700，有组 0750 且属组为 gid。已存在的目录不改。
bool makeDirs(const std::string& dir, gid_t gid, std::string* error) {
    if (dir.empty()) return true;
    const bool grouped = gid != static_cast<gid_t>(-1);
    size_t pos = 0;
    while (pos != std::string::npos) {
        pos = dir.find('/', pos + 1);
        const std::string part = dir.substr(0, pos);
        if (part.empty()) continue;
        if (mkdir(part.c_str(), grouped ? 0750 : 0700) != 0) {
            if (errno == EEXIST) continue;
            *error = "cannot create " + part + ": " + std::strerror(errno);
            return false;
        }
        // mkdir 的权限受 umask 影响：新建的目录显式再设一次
        if (grouped && (chown(part.c_str(), static_cast<uid_t>(-1), gid) != 0 || chmod(part.c_str(), 0750) != 0)) {
            *error = "cannot give " + part + " to the socket group: " + std::strerror(errno);
            return false;
        }
    }
    struct stat st {};
    if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        *error = dir + " is not a directory";
        return false;
    }
    return true;
}

bool socketIsLive(const sockaddr_un& addr) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    const bool live = connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
    close(fd);
    return live;
}

bool validId(const json& id) {
    return id.is_string() || id.is_number_unsigned() ||
        (id.is_number_integer() && id.get<int64_t>() >= 0);
}

}  // namespace

VoiceBusReply VoiceBusError(const std::string& code, const std::string& message) {
    VoiceBusReply reply;
    reply.ok = false;
    reply.code = code;
    reply.message = message;
    return reply;
}

bool ParseVoiceBusCommand(const std::string& line, VoiceBusCommand* cmd, VoiceBusReply* error) {
    const auto fail = [error](const std::string& message) {
        *error = VoiceBusError("bad_request", message);
        return false;
    };
    const json request = json::parse(line, nullptr, false);
    if (request.is_discarded() || !request.is_object()) return fail("not a JSON object");
    if (auto it = request.find("id"); it != request.end() && validId(*it)) cmd->id = *it;
    const auto version = request.find("v");
    if (version == request.end() || !version->is_number_integer() ||
            version->get<int64_t>() != VoiceBus::kProtocolVersion) {
        return fail("unsupported protocol version");
    }
    const auto type = request.find("type");
    if (type == request.end() || !type->is_string() || type->get<std::string>() != "cmd") {
        return fail("type must be \"cmd\"");
    }
    if (cmd->id.is_null()) return fail("id must be a string or a non-negative integer");
    const auto name = request.find("name");
    if (name == request.end() || !name->is_string() || name->get<std::string>().empty()) {
        return fail("name must be a non-empty string");
    }
    cmd->name = name->get<std::string>();
    if (auto args = request.find("args"); args != request.end() && !args->is_null()) {
        if (!args->is_object()) return fail("args must be an object");
        cmd->args = *args;
    }
    return true;
}

std::string EncodeVoiceBusEvent(
        uint64_t seq, int64_t stamp_ns, const std::string& name, const json& data) {
    const json event = {
        {"v", VoiceBus::kProtocolVersion},
        {"type", "event"},
        {"name", name},
        {"seq", seq},
        {"stamp_ns", stamp_ns},
        {"clock_domain", "monotonic"},
        {"data", data},
    };
    return event.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
}

std::string EncodeVoiceBusReply(const json& id, const VoiceBusReply& reply) {
    const json encoded = {
        {"v", VoiceBus::kProtocolVersion},
        {"type", "reply"},
        {"id", id},
        {"ok", reply.ok},
        {"code", reply.code},
        {"message", reply.message},
        {"data", reply.data},
    };
    return encoded.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
}

struct VoiceBus::Impl {
    struct Client {
        int fd;
        uint64_t sequence = 0;
        std::string in;
        std::string out;
        bool eof = false;
        bool overflow = false;
    };

    std::string socket_group;
    std::string path;
    dev_t socket_dev = 0;
    ino_t socket_ino = 0;
    int listen_fd = -1;
    std::thread thread;
    std::atomic<bool> stop_requested{false};

    // Only the socket thread dispatches commands and events. Stop joins it
    // before flushing or releasing connections.
    std::vector<Client> clients;
    Broker broker;

    Impl(Device& device, BusRoles roles, const std::string& group)
        : socket_group(group), broker(device, std::move(roles),
            [this](int fd, const Event& event) { SendEvent(fd, event); }) {}

    void SendEvent(int fd, const Event& event) {
        for (auto& client : clients) {
            if (client.fd != fd || client.eof || client.overflow) continue;
            const auto stamp = event.stamp_ns ? event.stamp_ns : monotonicNs();
            Enqueue(&client, EncodeVoiceBusEvent(++client.sequence, stamp, event.name, event.data));
            return;
        }
    }

    void Enqueue(Client* client, const std::string& line) {
        if (client->overflow) return;
        if (client->out.size() + line.size() > kMaxQueuedBytes) {
            client->overflow = true;
            return;
        }
        client->out += line;
    }

    std::string EncodeHello(const json& state) {
        const json hello = {
            {"v", kProtocolVersion},
            {"type", "hello"},
            {"seq", 0},  // 每个连接独立编号，首条事件为 1
            {"stamp_ns", monotonicNs()},
            {"clock_domain", "monotonic"},
            {"data", {{"protocol", kProtocolVersion}, {"state", state}}},
        };
        return hello.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    }

    void AcceptClients() {
        while (!stop_requested.load()) {
            const int fd = accept(listen_fd, nullptr, nullptr);
            if (fd < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    // 如 EMFILE：连接留在队列里，poll 会立刻再报，稍等一下免得空转。
                    logLine(std::string("accept 失败: ") + std::strerror(errno));
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                return;
            }
            if (!setNonBlockingCloexec(fd)) {
                close(fd);
                continue;
            }
            disableSigpipe(fd);
            VoiceBusReply hello;
            if (clients.size() >= kMaxClients) {
                hello = VoiceBusError("busy", "too many bus clients");
            } else {
                uid_t uid;
#ifdef __linux__
                struct ucred cred {};
                socklen_t len = sizeof(cred);
                if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) || len != sizeof(cred)) {
                    close(fd);
                    continue;
                }
                uid = cred.uid;
#else
                gid_t gid;
                if (getpeereid(fd, &uid, &gid)) { close(fd); continue; }
#endif
                hello = broker.connect(fd, uid);
            }
            if (!hello.ok) {
                const auto line = EncodeVoiceBusReply(nullptr, hello);
                (void)send(fd, line.data(), line.size(), MSG_NOSIGNAL);
                close(fd);
                continue;
            }
            clients.push_back({fd, 0, {}, EncodeHello(hello.data)});
        }
    }

    void Reject(Client* client, const std::string& message) {
        Enqueue(client, EncodeVoiceBusReply(nullptr, VoiceBusError("bad_request", message)));
        client->in.clear();
        client->eof = true;
    }

    void HandleLine(Client* client, const std::string& line) {
        VoiceBusCommand cmd;
        VoiceBusReply reply;
        if (ParseVoiceBusCommand(line, &cmd, &reply)) {
            try {
                reply = broker.command(client->fd, cmd);
            } catch (const json::exception&) {
                reply = VoiceBusError("bad_request", "invalid command argument");
            } catch (const std::exception& e) {
                reply = VoiceBusError("internal", e.what());
            }
        }
        const std::string encoded = EncodeVoiceBusReply(cmd.id, reply);
        Enqueue(client, encoded);
    }

    void ReadClient(Client* client) {
        char buf[4096];
        for (;;) {
            const ssize_t n = recv(client->fd, buf, sizeof(buf), 0);
            if (n > 0) {
                client->in.append(buf, static_cast<size_t>(n));
                if (client->in.size() > kMaxLineBytes + sizeof(buf)) break;
                continue;
            }
            if (n == 0) {
                client->eof = true;
            } else if (errno == EINTR) {
                continue;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                client->eof = true;
            }
            break;
        }

        size_t start = 0;
        for (;;) {
            const size_t newline = client->in.find('\n', start);
            if (newline == std::string::npos) break;
            std::string line = client->in.substr(start, newline - start);
            start = newline + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (line.size() > kMaxLineBytes) {
                Reject(client, "line too long");
                return;
            }
            HandleLine(client, line);
        }
        client->in.erase(0, start);
        if (client->in.size() > kMaxLineBytes) Reject(client, "line too long");
    }

    // 返回 false 表示连接已坏。
    bool Flush(Client* client) {
        while (!client->out.empty()) {
            const ssize_t n = send(client->fd, client->out.data(), client->out.size(), MSG_NOSIGNAL);
            if (n > 0) {
                client->out.erase(0, static_cast<size_t>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        return true;
    }

    void Loop() {
        std::vector<pollfd> fds;
        while (!stop_requested.load(std::memory_order_acquire)) {
            fds.clear();
            fds.push_back({listen_fd, POLLIN, 0});
            for (const auto& client : clients) {
                short events = client.eof ? 0 : POLLIN;
                if (!client.out.empty()) events |= POLLOUT;
                fds.push_back({client.fd, events, 0});
            }
            // Poll at the audio frame cadence even when there are no commands.
            if (poll(fds.data(), fds.size(), 10) < 0) {
                if (errno == EINTR) continue;
                logLine(std::string("poll 失败: ") + std::strerror(errno));
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            if (stop_requested.load()) break;
            broker.tick();
            for (size_t i = 0; i < clients.size(); ++i) {
                if (fds[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) ReadClient(&clients[i]);
            }
            if (fds[0].revents & POLLIN) AcceptClients();

            for (auto it = clients.begin(); it != clients.end();) {
                Client* client = &*it;
                const bool healthy = !client->overflow && Flush(client);
                if (client->overflow) {
                    logLine("连接积压超过 " + std::to_string(kMaxQueuedBytes) + " 字节，断开");
                }
                if (!healthy || (client->eof && client->out.empty())) {
                    broker.disconnect(client->fd);
                    close(client->fd);
                    it = clients.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    void CloseAll() {
        for (auto& client : clients) {
            if (!client.overflow) Flush(&client);
            broker.disconnect(client.fd);
            close(client.fd);
        }
        clients.clear();
        if (listen_fd >= 0) close(listen_fd);
        listen_fd = -1;
    }
};

VoiceBus::VoiceBus(Device& device, BusRoles roles, const std::string& group)
    : impl_(std::make_unique<Impl>(device, std::move(roles), group)) {}

VoiceBus::~VoiceBus() {
    Stop();
}

bool VoiceBus::Start(const std::string& socket_path, std::string* error) {
    Impl& d = *impl_;
    const auto fail = [&](const std::string& message) {
        if (error) *error = message;
        d.CloseAll();
        return false;
    };
    if (d.thread.joinable()) {
        if (error) *error = "voice bus already started";
        return false;
    }
    sockaddr_un addr {};
    if (socket_path.empty()) return fail("socket path is empty");
    if (!fillAddress(socket_path, &addr)) {
        return fail("socket path is longer than " + std::to_string(sizeof(addr.sun_path) - 1) + " bytes");
    }
    gid_t gid = static_cast<gid_t>(-1);
    if (!d.socket_group.empty()) {
        group gr {};
        group* found = nullptr;
        std::vector<char> buf(16384);
        if (getgrnam_r(d.socket_group.c_str(), &gr, buf.data(), buf.size(), &found) != 0 || found == nullptr) {
            return fail("unknown socket group " + d.socket_group);
        }
        gid = gr.gr_gid;
    }
    const size_t slash = socket_path.find_last_of('/');
    std::string dir_error;
    if (slash != std::string::npos && slash > 0 && !makeDirs(socket_path.substr(0, slash), gid, &dir_error)) {
        return fail(dir_error);
    }

    struct stat st {};
    if (lstat(socket_path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) return fail(socket_path + " exists and is not a socket");
        if (socketIsLive(addr)) return fail("another process is already serving " + socket_path);
        if (unlink(socket_path.c_str()) != 0) {
            return fail("cannot remove stale socket " + socket_path + ": " + std::strerror(errno));
        }
    }

    d.listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (d.listen_fd < 0) return fail(std::string("socket: ") + std::strerror(errno));
    if (bind(d.listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        return fail("bind " + socket_path + ": " + std::strerror(errno));
    }
    if (gid != static_cast<gid_t>(-1) && chown(socket_path.c_str(), static_cast<uid_t>(-1), gid) != 0) {
        const std::string message = "cannot give " + socket_path + " to group " + d.socket_group + ": " +
            std::strerror(errno) + " (the process must be a member of that group)";
        unlink(socket_path.c_str());
        return fail(message);
    }
    if (chmod(socket_path.c_str(), gid != static_cast<gid_t>(-1) ? 0660 : 0600) != 0 ||
            lstat(socket_path.c_str(), &st) != 0 ||
            listen(d.listen_fd, 16) != 0 || !setNonBlockingCloexec(d.listen_fd)) {
        const std::string message = socket_path + ": " + std::strerror(errno);
        unlink(socket_path.c_str());
        return fail(message);
    }
    d.socket_dev = st.st_dev;
    d.socket_ino = st.st_ino;
    d.path = socket_path;
    d.stop_requested.store(false, std::memory_order_release);
    d.thread = std::thread([&d]() { d.Loop(); });
    return true;
}

void VoiceBus::Stop() {
    Impl& d = *impl_;
    if (!d.thread.joinable()) return;
    d.stop_requested.store(true, std::memory_order_release);
    d.thread.join();
    d.CloseAll();
    // 只删自己建的那个文件：期间若被别的进程换掉就不动。
    struct stat st {};
    if (lstat(d.path.c_str(), &st) == 0 && st.st_dev == d.socket_dev && st.st_ino == d.socket_ino) {
        unlink(d.path.c_str());
    }
}

}  // namespace voicekit
