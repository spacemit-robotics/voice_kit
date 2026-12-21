// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/client.hpp>

#include <curl/curl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>

namespace voicekit {
using json = nlohmann::json;

DeviceClient::DeviceClient(const std::string& path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) throw std::invalid_argument("socket path");
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) throw std::runtime_error("socket failed");
    timeval timeout{2, 0};
#ifdef SO_NOSIGPIPE
    int on = 1;
    if (setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on))) {
        close(fd_);
        throw std::runtime_error("SO_NOSIGPIPE failed");
    }
#endif
    if (setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) {
        const int error = errno;
        close(fd_);
        throw std::runtime_error(path + ": " + std::strerror(error));
    }
}

DeviceClient::~DeviceClient() {
    close(fd_);
}

void observeWakes(const std::function<bool(const json&)>& on_wake, const std::string& path) {
    if (!on_wake)
        throw std::invalid_argument("missing wake callback");
    DeviceClient client(path);
    const auto role = client.read().at("data").at("state").at("role").get<std::string>();
    if (role != "wake_observer" && role != "observer")
        throw std::runtime_error("observeWakes requires a wake_observer or observer account");
    for (;;) {
        const auto msg = client.read(-1);
        if (msg.at("type") == "event" && msg.at("name") == "wake" && !on_wake(msg.at("data")))
            return;
    }
}

uint64_t DeviceClient::send(const std::string& name, json args) {
    const auto id = next_id_++;
    const std::string line = json{{"v", 1}, {"type", "cmd"}, {"name", name},
                                    {"args", std::move(args)}, {"id", id}}.dump() + '\n';
    if (line.size() > 65536) throw std::invalid_argument("command too large");
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    for (size_t offset = 0; offset < line.size();) {
        const auto n = ::send(fd_, line.data() + offset, line.size() - offset, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("send failed");
        offset += n;
    }
    return id;
}

json DeviceClient::read(int timeout_ms) {
    using std::chrono::duration_cast;
    using std::chrono::milliseconds;
    using std::chrono::steady_clock;
    const auto deadline = steady_clock::now() + milliseconds(timeout_ms);
    for (;;) {
        const auto pos = buffer_.find('\n');
        if (pos != std::string::npos) {
            auto msg = json::parse(buffer_.substr(0, pos));
            buffer_.erase(0, pos + 1);
            if (msg.at("v") != 1) throw std::runtime_error("unexpected bus version");
            if (!hello_) {
                if (msg.at("type") != "hello") throw std::runtime_error(msg.value("code", "missing hello"));
                seq_ = msg.at("seq").get<uint64_t>();
                hello_ = true;
            } else if (msg.at("type") == "event" && msg.at("seq") != ++seq_) {
                throw std::runtime_error("event gap");
            }
            return msg;
        }
        if (buffer_.size() > 1024 * 1024) throw std::runtime_error("oversize reply");
        pollfd pfd{fd_, POLLIN, 0};
        auto left = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
        if (left < 0 && timeout_ms >= 0) throw std::runtime_error("read timeout");
        int rc = poll(&pfd, 1, timeout_ms < 0 ? -1 : static_cast<int>(left));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) throw std::runtime_error("poll failed or timed out");
        char data[8192];
        const auto n = recv(fd_, data, sizeof(data), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("bus disconnected");
        buffer_.append(data, static_cast<size_t>(n));
    }
}

namespace {
size_t append(char* ptr, size_t size, size_t count, void* out) {
    auto& result = *static_cast<std::string*>(out);
    if (size * count > 16 * 1024 * 1024 - result.size()) return 0;
    try {
        result.append(ptr, size * count);
        return size * count;
    } catch (...) {
        return 0;
    }
}

std::string post(const std::string& path, const std::string& route, const std::string& body,
                const char* content = nullptr, const std::string& speaker = {}) {
    static const auto init = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (init != CURLE_OK || path.empty()) throw std::runtime_error("api initialization failed");
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    auto* h = curl.get();
    if (!h) throw std::runtime_error("curl init failed");
    std::string out;
    std::unique_ptr<curl_mime, decltype(&curl_mime_free)> mime(nullptr, curl_mime_free);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    auto set = [h](CURLoption opt, auto value) {
        if (curl_easy_setopt(h, opt, value) != CURLE_OK) throw std::runtime_error("curl option failed");
    };
    set(CURLOPT_UNIX_SOCKET_PATH, path.c_str());
    set(CURLOPT_PROXY, "");
    std::string url = "http://localhost" + route;
    if (!speaker.empty()) {
        if (speaker.size() > 128 || speaker.find('\0') != std::string::npos)
            throw std::invalid_argument("invalid speaker name");
        std::unique_ptr<char, decltype(&curl_free)> escaped(curl_easy_escape(h, speaker.c_str(), 0), curl_free);
        if (!escaped) throw std::runtime_error("speaker encoding failed");
        url += std::string("?name=") + escaped.get();
    }
    set(CURLOPT_URL, url.c_str());
    set(CURLOPT_TIMEOUT, 65L);
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_WRITEFUNCTION, append);
    set(CURLOPT_WRITEDATA, &out);
    if (content) {
        headers.reset(curl_slist_append(nullptr, content));
        if (!headers) throw std::bad_alloc();
        set(CURLOPT_HTTPHEADER, headers.get());
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        set(CURLOPT_POSTFIELDS, body.data());
    } else {
        mime.reset(curl_mime_init(h));
        auto* part = mime ? curl_mime_addpart(mime.get()) : nullptr;
        if (!part || curl_mime_name(part, "file") || curl_mime_filedata(part, body.c_str()))
            throw std::runtime_error("audio upload failed");
        set(CURLOPT_MIMEPOST, mime.get());
    }
    auto rc = curl_easy_perform(h);
    if (rc != CURLE_OK) throw std::runtime_error(curl_easy_strerror(rc));
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) throw std::runtime_error(route + " HTTP " + std::to_string(status));
    return out;
}
}  // namespace

InferenceClient::InferenceClient(std::string path) : path_(std::move(path)) {}

json InferenceClient::recognize(const std::string& file) const {
    return json::parse(post(path_, "/v1/asr/recognize", file));
}

json InferenceClient::vad(const std::string& file) const {
    return json::parse(post(path_, "/v1/vad/analyze", file));
}

json InferenceClient::kws(const std::vector<int16_t>& samples) const {
    if (samples.empty()) throw std::invalid_argument("empty audio");
    std::string pcm(reinterpret_cast<const char*>(samples.data()), samples.size() * sizeof(int16_t));
    return json::parse(post(path_, "/v1/kws/detect", pcm, "Content-Type: audio/pcm"));
}

json InferenceClient::speaker(const std::string& action, const std::string& name,
                                const std::string& file) const {
    if (action != "enroll" && action != "verify" && action != "identify" && action != "remove" && action != "list")
        throw std::invalid_argument("invalid voiceprint action");
    const bool audio = action != "list" && action != "remove";
    const bool named = action != "list" && action != "identify";
    if (audio != !file.empty() || named != !name.empty())
        throw std::invalid_argument("invalid voiceprint arguments");
    return json::parse(post(path_, "/v1/voiceprint/" + action, file,
                            audio ? nullptr : "Content-Type: application/octet-stream", name));
}

json InferenceClient::chat(const json& request) const {
    if (request.value("stream", false)) throw std::invalid_argument("chat expects a non-streaming request");
    return json::parse(post(path_, "/v1/llm/chat/completions", request.dump(), "Content-Type: application/json"));
}

std::string InferenceClient::synthesize(const json& request) const {
    return post(path_, "/v1/tts/synthesize", request.dump(), "Content-Type: application/json");
}
}  // namespace voicekit
