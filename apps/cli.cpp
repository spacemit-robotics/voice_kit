// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#include <voicekit/core.hpp>
#include <voicekit/client.hpp>
#include <algorithm>
#include <filesystem>  // NOLINT(build/c++17) - VoiceKit requires C++17
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include "../src/core/file_lock.hpp"

namespace fs = std::filesystem;
using voicekit::Json;
namespace {
const char* usage = R"(voicekit-cli [--config FILE] [--socket PATH] COMMAND
    asr | vad | kws       [run] FILE.wav
    tts                   [run] TEXT -o OUTPUT.wav
    voiceprint            enroll NAME FILE | verify NAME FILE | identify FILE | list | remove NAME
    llm                   TEXT [--model NAME] (service)
    MODULE                info [--model NAME] [--schema] | models | get | set --KEY VALUE ... | reset
    status | watch | wake | say TEXT [PRIORITY]
Options: --backend local|service, --model NAME, --model-dir DIR, --threads N
Use MODULE info for model-specific options. Local recognition expects mono 16 kHz.
)";
std::string pop(std::vector<std::string>& args) {
    if (args.empty())
        throw std::invalid_argument("missing argument");
    auto s = args.front();
    args.erase(args.begin());
    return s;
}
void requireEmpty(const std::vector<std::string>& args) {
    if (!args.empty())
        throw std::invalid_argument("unexpected argument: " + args.front());
}
std::string flagName(std::string key) {
    std::replace(key.begin(), key.end(), '_', '-');
    return "--" + key;
}
Json parseCores(const std::string& value) {
    if (value == "auto")
        return Json::array();
    const std::invalid_argument invalid("expected --a100-cores 0-3,5 or auto (IDs 0-7)");
    size_t pos = 0;
    auto readId = [&]() {
        if (pos == value.size() || value[pos] < '0' || value[pos] > '7')
            throw invalid;
        return value[pos++] - '0';
    };
    Json cores = Json::array();
    for (;;) {
        const int first = readId();
        int last = first;
        if (pos < value.size() && value[pos] == '-') {
            ++pos;
            last = readId();
        }
        if (last < first || cores.size() + (last - first + 1) > 8)
            throw invalid;
        for (int core = first; core <= last; ++core)
            cores.push_back(core);
        if (pos == value.size())
            return cores;
        if (value[pos++] != ',')
            throw invalid;
    }
}
fs::path configPath() {
    if (auto p = std::getenv("XDG_CONFIG_HOME"))
        return fs::path(p) / "voicekit/config.json";
    if (auto p = std::getenv("HOME"))
        return fs::path(p) / ".config/voicekit/config.json";
    throw std::runtime_error("specify --config FILE");
}
void saveConfig(const fs::path& path, const Json& cfg) {
    auto tmp = path.string() + ".tmp.XXXXXX";
    const int fd = mkstemp(tmp.data());
    if (fd < 0)
        throw std::runtime_error("cannot create config");
    auto data = cfg.dump(2) + "\n";
    const bool ok =
        write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()) && fsync(fd) == 0;
    if (close(fd) != 0 || !ok || rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        throw std::runtime_error("cannot save config");
    }
}
int device(const std::string& socket, const std::string& name, std::vector<std::string> args) {
    Json payload = Json::object();
    if (name == "say") {
        payload["text"] = pop(args);
        if (!args.empty())
            payload["priority"] = pop(args);
    }
    requireEmpty(args);
    voicekit::DeviceClient client(socket.empty() ? "/run/voicekit/voice.sock" : socket);
    auto hello = client.read();
    if (name == "watch") {
        std::cout << hello.dump() << std::endl;
        for (;;)
            std::cout << client.read(-1).dump() << std::endl;
    }
    auto id = client.send(name, payload);
    uint64_t turn = 0, ended = 0;
    bool completed = false;
    do {
        auto msg = client.read(turn ? -1 : 2500);
        std::cout << msg.dump() << std::endl;
        if (msg.value("id", uint64_t{0}) == id) {
            if (!msg.at("ok").get<bool>())
                return 1;
            if (name != "say")
                return 0;
            turn = msg.at("data").at("turn_id");
        } else if (msg.value("name", "") == "turn.end") {
            ended = msg.at("data").at("turn_id");
            completed = msg.at("data").at("status") == "completed";
        }
    } while (!turn || turn != ended);
    return completed ? 0 : 1;
}
#ifdef VK_NATIVE
// Several model SDKs print startup logs to stdout. Preserve a machine-readable result on fd 1.
struct LogRedirect {
    int saved;
    LogRedirect() : saved(dup(STDOUT_FILENO)) {
        if (saved < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
            throw std::runtime_error("cannot redirect SDK logs");
    }
    ~LogRedirect() {
        std::cout.flush();
        fflush(stdout);
        dup2(saved, STDOUT_FILENO);
        close(saved);
    }
};
#endif
struct SpeakerArgs {
    std::string action, name, file;
    explicit SpeakerArgs(std::vector<std::string> args) : action(pop(args)) {
        if (action == "enroll" || action == "verify" || action == "remove")
            name = pop(args);
        if (action != "list" && action != "remove")
            file = pop(args);
        requireEmpty(args);
    }
};
#ifdef VK_NATIVE
Json local(const std::string& module, const Json& config, std::vector<std::string> args,
            const std::string& output) {
    LogRedirect redirect;
    voicekit::FileLock db;
    if (module == "voiceprint" && !config.value("database", "").empty())
        db.acquire(config.at("database").get<std::string>());
    voicekit::Engine engine(module, config);
    if (module == "voiceprint") {
        SpeakerArgs s(std::move(args));
        return engine.speaker(s.action, s.name, s.file.empty() ? voicekit::Audio{} : voicekit::Audio::load(s.file));
    }
    auto input = pop(args);
    requireEmpty(args);
    if (module == "tts") {
        auto audio = engine.synthesize(input);
        audio.save(output);
        return {{"output", output}, {"rate", audio.rate}, {"channels", audio.channels}};
    }
    auto audio = voicekit::Audio::load(input);
    return module == "asr" ? engine.recognize(audio) : engine.detect(audio);
}
#endif
Json service(const std::string& path, const std::string& module, Json opts, std::vector<std::string> args,
            const std::string& output) {
    voicekit::InferenceClient api(path.empty() ? "/run/voicekit/api.sock" : path);
    if (module == "voiceprint" && opts.empty()) {
        SpeakerArgs s(std::move(args));
        return api.speaker(s.action, s.name, s.file);
    }
    auto input = pop(args);
    requireEmpty(args);
    if (module == "llm") {
        for (auto& [k, v] : opts.items())
            if (k != "model")
                throw std::invalid_argument("unknown llm option: " + k);
        opts["messages"] = Json::array({{{"role", "user"}, {"content", input}}});
        return api.chat(opts);
    }
    if (!opts.empty())
        throw std::invalid_argument("service inference uses the server's model profile");
    if (module == "asr")
        return api.recognize(input);
    if (module == "vad")
        return api.vad(input);
    if (module == "kws") {
        auto a = voicekit::Audio::load(input);
        if (a.rate != 16000 || a.channels != 1)
            throw std::invalid_argument("expected 16 kHz mono PCM");
        std::vector<int16_t> samples;
        for (float s : a.samples)
            samples.push_back(static_cast<int16_t>(std::clamp(s * 32768.f, -32768.f, 32767.f)));
        return api.kws(samples);
    }
    if (module != "tts")
        throw std::invalid_argument("unknown service module: " + module);
    auto bytes = api.synthesize({{"text", input}, {"response_format", "wav"}});
    if (bytes.substr(0, 4) != "RIFF")
        throw std::runtime_error("expected WAV from TTS");
    std::ofstream f(output, std::ios::binary);
    if (!(f.write(bytes.data(), bytes.size()).flush()))
        throw std::runtime_error("cannot write WAV");
    return {{"output", output}};
}
int run(int argc, char** argv) {
    std::string socket, backend, output, config;
    std::vector<std::string> args;
    std::map<std::string, std::string> options;
    bool asSchema = false;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k == "--help" || k == "-h") {
            std::cout << usage;
            return 0;
        }
        if (k == "--schema") {
            asSchema = true;
            continue;
        }
        if (k == "--") {
            while (++i < argc)
                args.emplace_back(argv[i]);
            break;
        }
        if (k.rfind("--", 0) != 0 && k != "-o") {
            args.push_back(k);
            continue;
        }
        if (++i == argc)
            throw std::invalid_argument("missing value for " + k);
        std::string v = argv[i];
        if (k == "--socket")
            socket = v;
        else if (k == "--config")
            config = v;
        else if (k == "--backend")
            backend = v;
        else if (k == "--output" || k == "-o")
            output = v;
        else {
            k.erase(0, 2);
            std::replace(k.begin(), k.end(), '-', '_');
            options[k] = v;
        }
    }
    if (args.empty()) {
        std::cout << usage;
        return 0;
    }
    const auto module = pop(args);
    if (module == "status" || module == "watch" || module == "wake" || module == "say") {
        if (!options.empty() || !backend.empty() || !config.empty() || !output.empty() || asSchema)
            throw std::invalid_argument("invalid device options");
        return device(socket, module, args);
    }
    std::string action = "run";
    const std::set<std::string> commands = {"info", "models", "list", "get", "set", "reset", "run"};
    if (!args.empty() && commands.count(args.front()) && !(module == "voiceprint" && args.front() == "list"))
        action = pop(args);
    if (asSchema && action != "info")
        throw std::invalid_argument("--schema requires info");
    if (!output.empty() && (module != "tts" || action != "run"))
        throw std::invalid_argument("unexpected --output");
    if (action == "run" && module == "tts" && output.empty())
        throw std::invalid_argument("specify -o OUTPUT.wav");
    if (action == "run" &&
        (backend == "service" || (!socket.empty() && backend.empty()) || module == "llm")) {
        if (!config.empty() || (!backend.empty() && backend != "service"))
            throw std::invalid_argument("incompatible service options");
        std::cout << service(socket, module, options, std::move(args), output).dump() << std::endl;
        return 0;
    }
    if (!socket.empty() || (!backend.empty() && backend != "local"))
        throw std::invalid_argument("invalid backend or socket");
    if (action != "run")
        requireEmpty(args);
    if (action == "models" || action == "list") {
        if (!options.empty())
            throw std::invalid_argument("unexpected model list option");
        std::cout << Json(voicekit::models(module)).dump() << std::endl;
        return 0;
    }
    const fs::path path = config.empty() ? configPath() : fs::path(config);
    const bool writing = action == "set" || action == "reset";
    voicekit::FileLock lock;
    if (writing) {
        if (!path.parent_path().empty())
            fs::create_directories(path.parent_path());
        lock.acquire(path);
    }
    if (!config.empty() && !writing && !fs::exists(path))
        throw std::runtime_error("missing config " + config);
    auto cfg = fs::exists(path) ? voicekit::loadConfig(path) : Json::object();
    auto current = cfg.value(module, Json::object());
    if (!current.is_object())
        throw std::invalid_argument("invalid module configuration");
    if (action == "reset")
        current = Json::object();
    if (options.count("model") && !current.empty()) {
        const auto previous = current.contains("model")
                                    ? current.at("model")
                                    : voicekit::schema(module).at("properties").at("model").at("default");
        if (options.at("model") != previous)
            current = Json::object();
    }
    const auto desc =
        voicekit::schema(module, options.count("model") ? options.at("model") : current.value("model", ""));
    const auto& props = desc.at("properties");
    if (action == "info") {
        if (options.size() != options.count("model"))
            throw std::invalid_argument("info accepts --model and --schema");
        if (asSchema)
            std::cout << desc.dump(2) << std::endl;
        else {
            std::cout << desc.at("title").get<std::string>() << "  native=" << voicekit::nativeAvailable()
                        << "  models=" << desc.at("x-models") << "\n";
            if (desc.contains("x-input-channels"))
                std::cout << "  input channels=" << desc.at("x-input-channels") << "\n";
            for (auto& [key, p] : props.items()) {
                std::cout << "  " << flagName(key) << "  " << p.at("type").get<std::string>()
                            << "  default=" << p.at("default");
                if (p.contains("enum"))
                    std::cout << "  choices=" << p["enum"];
                if (p.contains("description"))
                    std::cout << "  " << p["description"].get<std::string>();
                std::cout << std::endl;
            }
        }
        return 0;
    }
    if ((action == "get" || action == "reset") && !options.empty())
        throw std::invalid_argument("unexpected option");
    if (action == "set" && options.empty())
        throw std::invalid_argument("nothing to set");
    for (auto& [key, s] : options) {
        if (!props.contains(key))
            throw std::invalid_argument("unsupported " + flagName(key) + " for " +
                                        desc.at("title").get<std::string>());
        if (key == "a100_cores") {
            const auto cores = parseCores(s);
            if (cores.empty()) {
                current.erase(key);
            } else {
                // An explicit selection supersedes a previous profile's thread count.
                if (!options.count("threads"))
                    current.erase("threads");
                current[key] = cores;
            }
        } else {
            current[key] = props[key]["type"] == "string" ? Json(s) : Json::parse(s);
        }
    }
    auto effective = voicekit::resolve(module, current);
    if (writing) {
        if (action == "reset")
            cfg.erase(module);
        else
            cfg[module] = current;
        saveConfig(path, cfg);
    }
    if (action != "run") {
        std::cout << effective.dump(2) << std::endl;
        return 0;
    }
#ifdef VK_NATIVE
    std::cout << local(module, effective, args, output).dump() << std::endl;
    return 0;
#else
    throw std::runtime_error("no native SDK in this build, use --backend service");
#endif
}
}  // namespace
int main(int argc, char** argv) {
    umask(0077);
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "voicekit-cli: " << e.what() << std::endl;
        return 1;
    }
}
