// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/server.hpp>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>  // NOLINT(build/c++17) - VoiceKit requires C++17
#include <grp.h>
#include <iostream>
#include <regex>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#ifdef VK_TEST_DEVICE
#include "test_device.hpp"
#endif

extern char** environ;
namespace {
using voicekit::Json;
using voicekit::Server;
using voicekit::Device;
using voicekit::loadConfig;
using voicekit::nativeAvailable;
using voicekit::resolve;
using voicekit::schema;
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;
namespace fs = std::filesystem;
volatile sig_atomic_t done = 0;
void stop(int) {
    done = 1;
}
void require(bool ok, const std::string& msg) {
    if (!ok)
        throw std::runtime_error(msg);
}
void allowed(const Json& cfg, const std::vector<std::string>& keys) {
    require(cfg.is_object(), "expected JSON object");
    for (auto& [k, v] : cfg.items()) {
        require(std::find(keys.begin(), keys.end(), k) != keys.end(), "unknown setting: " + k);
        if (v.is_string())
            require(v.get_ref<const std::string&>().find('\0') == std::string::npos, "invalid setting: " + k);
    }
}
gid_t validate(const Json& cfg) {
    allowed(cfg, {"runtime", "group", "users", "audio", "api"});
    fs::path dir = cfg.value("runtime", "/run/voicekit");
    require(dir.is_absolute() && dir.lexically_normal() == dir && !dir.filename().empty() &&
                dir.parent_path() != "/" && dir.string().size() + 12 < sizeof(sockaddr_un::sun_path),
            "runtime needs a dedicated absolute directory");
    gid_t gid = -1;
    if (cfg.contains("group")) {
        auto g = getgrnam(cfg.at("group").get<std::string>().c_str());
        require(g, "unknown socket group");
        gid = g->gr_gid;
    }
    if (cfg.contains("api")) {
        auto& api = cfg.at("api");
        allowed(api, {"gateway", "local", "voiceprint_write", "kws_model_dir", "max_inflight", "share_group",
                        "python"});
        auto local = api.value("local", Json::object());
        allowed(local, {"asr", "tts", "vad", "kws", "voiceprint"});
        for (auto& [module, profile] : local.items()) {
            const auto options = resolve(module, profile);
            if (module == "kws")
                require(schema(module, options.at("model")).value("x-input-channels", 1) == 1,
                        "api.local.kws requires a mono preset");
        }
        require(local.empty() || nativeAvailable(), "api.local requires a VOICEKIT_NATIVE build");
        require(!local.contains("kws") || !api.contains("kws_model_dir"), "configure KWS only once");
        if (local.contains("voiceprint")) {
            auto db = local.at("voiceprint").value("database", "");
            require(fs::path(db).is_absolute(), "api.local.voiceprint requires an absolute database path");
        }
        require(!api.value("voiceprint_write", false) || local.contains("voiceprint"),
                "voiceprint_write requires local voiceprint");
        if (api.contains("gateway")) {
            std::smatch parts;
            auto origin = api.at("gateway").get<std::string>();
            require(std::regex_match(
                        origin, parts,
                        std::regex(R"(^https?://([A-Za-z0-9.-]+|\[[0-9a-fA-F:]+\])(:([0-9]{1,5}))?/?$)")) &&
                        (!parts[3].matched || (std::stoi(parts[3]) > 0 && std::stoi(parts[3]) < 65536)),
                    "invalid gateway origin");
        } else
            require(!local.empty() || api.contains("kws_model_dir"), "api needs local models or a gateway");
        for (auto k : {"python", "kws_model_dir"})
            if (api.contains(k))
                require(fs::path(api.at(k).get<std::string>()).is_absolute(), "absolute path required");
        auto slots = api.value("max_inflight", Json(1));
        require(slots.is_number_integer() && slots >= 1 && slots <= 8, "max_inflight must be 1..8");
        require(!api.value("share_group", false) || gid != gid_t(-1), "api.share_group needs group");
    }
    if (cfg.contains("audio")) {
        Server::validate(cfg);
        require(cfg.at("audio").is_object(), "audio needs SDK settings");
#if defined(VK_TEST_DEVICE)
#elif defined(VK_DEVICE)
        voicekit::VoiceSession::validate(cfg.at("audio"));
#else
        throw std::runtime_error("build with VOICEKIT_DEVICE for audio");
#endif
    } else
        require(cfg.contains("api") && !cfg.contains("users"), "configure audio and users, or api");
    return gid;
}

struct Runtime {
    int fd = -1;
    Runtime(const std::string& path, gid_t gid) {
        if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
            throw std::runtime_error("cannot create " + path);
        struct stat st{};
        require(!lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
                    !(st.st_mode & 0022),
                "runtime must be a private, owned directory");
        fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        require(fd >= 0 && !flock(fd, LOCK_EX | LOCK_NB), "runtime in use");
        if (gid != gid_t(-1))
            require(!fchown(fd, -1, gid) && !fchmod(fd, 0750), "cannot share runtime directory");
    }
    ~Runtime() {
        if (fd >= 0)
            close(fd);
    }
};

// Keep the listener alive across API restarts. The API has no device command endpoint.
class Api {
    std::string path_, python_, options_, script_;
    pid_t pid_ = -1;
    int fd_ = -1;
    struct stat file_{};
    std::chrono::steady_clock::time_point retry_{};

public:
    void bindSocket(const std::string& path, const Json& api, gid_t gid) {
        path_ = path;
        python_ = api.value("python", "/usr/bin/python3");
        script_ = VK_API_SCRIPT;
#if defined(__linux__) && !defined(VK_TEST_DEVICE)
        // Also works for a staged installation with an alternate prefix.
        auto exe = fs::read_symlink("/proc/self/exe");
        auto script = exe.parent_path().parent_path() / VK_API_RELATIVE;
        if (fs::is_regular_file(script))
            script_ = script.string();
        else if (fs::is_regular_file(exe.parent_path() / "api.py"))
            script_ = (exe.parent_path() / "api.py").string();
#endif
        options_ = api.dump();
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        require(path.size() < sizeof(addr.sun_path), "api socket path too long");
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        require(fd_ >= 0 && fcntl(fd_, F_SETFD, FD_CLOEXEC) == 0, "cannot create api listener");
        struct stat st{};
        if (!lstat(path.c_str(), &st)) {
            require(S_ISSOCK(st.st_mode) && st.st_uid == geteuid(), "unexpected api.sock file");
            int check = socket(AF_UNIX, SOCK_STREAM, 0);
            require(check >= 0, "cannot check existing API");
            int rc = connect(check, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            int error = errno;
            close(check);
            require(rc < 0 && error == ECONNREFUSED && !unlink(path.c_str()), "api socket in use");
        }
        require(
            bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && !lstat(path.c_str(), &file_),
            "cannot bind api.sock");
        bool share = api.value("share_group", false);
        require((!share || !chown(path.c_str(), -1, gid)) && !chmod(path.c_str(), share ? 0660 : 0600) &&
                    !listen(fd_, 32),
                "cannot configure api.sock");
    }
    void supervise(bool standalone) {
        if (fd_ < 0)
            return;
        auto now = std::chrono::steady_clock::now();
        if (pid_ > 0) {
            if (waitpid(pid_, nullptr, WNOHANG) != pid_)
                return;
            pid_ = -1;
            require(!standalone, "inference API exited");
            std::cerr << "API exited, restarting\n";
            retry_ = now + 1s;
        }
        if (now < retry_)
            return;
        posix_spawn_file_actions_t actions;
        require(!posix_spawn_file_actions_init(&actions), "cannot initialize API launcher");
        int target = fd_ == 3 ? 4 : 3;
        auto descriptor = std::to_string(target);
        char* args[] = {python_.data(), script_.data(), options_.data(), descriptor.data(), nullptr};
        int rc = posix_spawn_file_actions_adddup2(&actions, fd_, target);
        if (!rc)
            rc = posix_spawn(&pid_, args[0], &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        if (rc) {
            pid_ = -1;
            require(!standalone, "cannot start inference API");
            std::cerr << "Cannot start API: " << std::strerror(rc) << "\n";
            retry_ = now + 2s;
        }
    }
    ~Api() {
        if (pid_ > 0) {
            kill(pid_, SIGTERM);
            for (int i = 0; i < 40 && waitpid(pid_, nullptr, WNOHANG) == 0; ++i)
                std::this_thread::sleep_for(100ms);
            if (waitpid(pid_, nullptr, WNOHANG) == 0) {
                kill(pid_, SIGKILL);
                waitpid(pid_, nullptr, 0);
            }
        }
        if (fd_ >= 0)
            close(fd_);
        struct stat st{};
        if (!lstat(path_.c_str(), &st) && st.st_dev == file_.st_dev && st.st_ino == file_.st_ino)
            unlink(path_.c_str());
    }
};
}  // namespace

int main(int argc, char** argv) try {
    std::string path = "/etc/voicekit/voicekit.json";
    bool check = false, prepare = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc)
            path = argv[++i];
        else if (arg == "--check")
            check = true;
        else if (arg == "--prepare-audio")
            prepare = true;
        else if (arg == "--help") {
            std::cout << "voicekitd [--config FILE] [--check | --prepare-audio]\n";
            return 0;
        } else
            throw std::invalid_argument("invalid option " + arg);
    }
    require(!(check && prepare), "--check and --prepare-audio are mutually exclusive");
    auto cfg = loadConfig(path);
    auto gid = validate(cfg);
    if (check)
        return 0;
    if (prepare) {
        // Resolve and open the configured models serially without touching sound devices or sockets.
        require(cfg.contains("audio"), "--prepare-audio requires an audio profile");
#ifdef VK_NATIVE
        const auto& audio = cfg.at("audio");
        for (const std::string module : {"kws", "vad", "asr", "tts", "voiceprint"}) {
            if ((module == "kws" && audio.value("wake", "kws") != "kws") ||
                (module == "voiceprint" && !audio.contains(module)))
                continue;
            voicekit::Engine engine(module, audio.value(module, Json::object()));
            std::cout << module << " ready\n";
        }
        return 0;
#else
        throw std::runtime_error("--prepare-audio requires a native build");
#endif
    }
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    umask(0077);
    auto dir = cfg.value("runtime", "/run/voicekit");
    Runtime runtime(dir, gid);
    Api api;
    if (cfg.contains("api")) {
        api.bindSocket(dir + "/api.sock", cfg.at("api"), gid);
        api.supervise(!cfg.contains("audio"));
    }
    std::unique_ptr<Device> device;
    std::unique_ptr<Server> bus;
    if (cfg.contains("audio")) {
#ifdef VK_TEST_DEVICE
        device = std::make_unique<voicekit::TestDevice>();
#elif defined(VK_DEVICE)
        device = std::make_unique<voicekit::VoiceSession>(cfg.at("audio"));
#endif
        bus = std::make_unique<Server>(*device, cfg);
    }
    while (!done) {
        api.supervise(!bus);
        std::this_thread::sleep_for(100ms);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "voicekitd: " << e.what() << "\n";
    return 1;
}
