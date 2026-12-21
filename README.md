# VoiceKit

面向机器人和嵌入式 Linux 的 C++17 语音 SDK。单项推理可直接链接库或调用 CLI。有多套应用共用麦克风和扬声器时，由一个 `voicekitd` 持有声卡，应用通过 Unix socket 协作。机器人负责对话策略、动作仲裁与安全决策。

| 使用场景 | CMake 目标 | 接口 |
|---|---|---|
| 处理已有音频、直接合成 | `VoiceKit::core` | `Audio`、`Engine`、`models`、`schema`、`resolve` |
| 应用独占声卡 | `VoiceKit::device` | `VoiceSession`，采集、WebRTC AEC3、KWS/HID、VAD、ASR、可选声纹、TTS 和打断 |
| 多应用共享设备 | `VoiceKit::client` | `DeviceClient` 连接 `voice.sock`，`InferenceClient` 连接 `api.sock` |
| 嵌入自己的服务 | `VoiceKit::server` | `Server(Device&, config)`，也可接入自定义 `Device` |

`voicekitd` 在进程内创建 `VoiceSession`。设备链路不依赖 Python、AI Gateway 或额外的音频程序。配置 `api` 后，服务管理一个独立的 Python HTTP/WebSocket 进程。它通过私有模块直接调用 C++ `Engine`，也可以转发到 AI Gateway。HTTP 和 WebSocket 均运行在本机 Unix socket 上，不监听 TCP 端口。

已有安装包时参考[安装与服务](#安装与服务)。单独克隆本仓库后可[从源码独立编译](#从源码独立编译)，也可[在 Robotics SDK 中编译](#在-robotics-sdk-中编译)。

## 先跑一个模型

```sh
voicekit-cli asr models
voicekit-cli asr info
voicekit-cli asr info --model sensevoice --schema
voicekit-cli asr set --model sensevoice --language zh
voicekit-cli asr get
voicekit-cli asr sample.wav
voicekit-cli asr reset

voicekit-cli vad sample.wav
voicekit-cli kws wake.wav --model-dir /path/to/xiaojin-v1
voicekit-cli tts '你好。' -o reply.wav
voicekit-cli tts info --model kokoro_zh
voicekit-cli tts run '你好。' --model kokoro_zh --voice zf_001 --threads 4 -o reply.wav

voicekit-cli voiceprint set --database "$HOME/speakers.db" --model-dir /path/to/campplus
voicekit-cli voiceprint enroll alice enroll.wav
voicekit-cli voiceprint verify alice another.wav
voicekit-cli voiceprint identify another.wav
voicekit-cli voiceprint list
voicekit-cli voiceprint remove alice
```

- 以上命令直接加载本地模型，无需服务或声卡。识别、声纹和 VAD 输入使用单声道 16 kHz 音频。KWS 的文件输入通道数由预设决定，见 `kws info --schema` 的 `x-input-channels`。例如 `xiaojin-4mic` 需要四通道交织的 16 kHz 音频。设备的 AEC 输出和服务的 KWS 接口只接受单声道预设。TTS 输出使用模型的采样率。模型文件不随包发布，默认使用各模型 SDK 的目录，可以用 `--model-dir` 指定。
- `info` 只列所选模型的选项。`--schema` 返回 JSON Schema，`x-models` 是本次编译支持的预设，`x-native` 表示是否链接模型 SDK。预设来自当前链接的 Model Zoo SDK 的 `AvailablePresets()`，列举时不会加载权重或探测服务。注册预设不保证后端已实现、权重已下载或服务已启动。例如当前 VAD SDK 注册了 `energy`，但尚未实现推理。`models` 和 `list` 都能列出预设，声纹的 `list` 专用于已注册用户。
- 配置优先级为命令行、本用户配置、预设。`set` 经校验后原子写入 `$XDG_CONFIG_HOME/voicekit/config.json`，默认 `~/.config/voicekit/config.json`。`--config FILE` 可指定独立配置。切换模型会清掉该模块原模型的专属参数。单次调用的覆盖不会落盘。`reset` 仅删除当前模块配置。
- `--backend` 选择 `local` 或 `service`。本地模型的 `--provider`、`--threads`、`--voice`、`--speaker-id`、`--voice-profile` 等取决于模型和底层 SDK，未知或越界参数会报错。例如 KWS 当前只支持单线程。支持 MOSS 的构建可以用 `tts info --model moss_tts_nano` 查看已生成音色文件的选项，`--voice-profile` 和 `--voice` 互斥。
- 用户配置只影响本地 CLI 推理。服务配置中的 `api.local.asr`、`audio.asr` 等使用同一套字段和校验规则，JSON 键名使用下划线。服务重启后生效。Gateway 负责自己的模型选择和并发限制。

### 在 K3 上选择 A100 核心

先用 `info` 查看当前模型是否提供 `--a100-cores`。VoiceKit 根据链接的 Model Zoo SDK 的 `SupportsA100Cores()` 决定是否显示该选项。旧 SDK、CPU 模型、外部推理服务和单独使用 llama.cpp 的模型不会显示这个选项。ASR 和 TTS 的头文件与静态库需要配套更新并重新链接。

```sh
voicekit-cli asr info --model sensevoice
voicekit-cli asr set --model sensevoice --a100-cores 0-3
voicekit-cli tts set --model matcha_zh_en --a100-cores 4-7
voicekit-cli asr get
voicekit-cli asr sample.wav --a100-cores 0,2
voicekit-cli asr set --a100-cores auto
```

逻辑编号 0 到 7 对应 Linux CPU 8 到 15。可以指定单个编号、连续范围或逗号分隔的组合，编号不能重复。指定核心时自动选择 `spacemit`，按核心数设置线程数，覆盖之前保存的线程数。显式指定的 `--threads` 必须与本次核心数一致。已设为 CPU 时需同时传 `--provider spacemit`。`auto` 清除选核偏好，保留其他显式设置。

服务端在 `api.local` 或设备的 `audio` 中按模块设置，客户端请求不能改动常驻模型。以下为 `api.local` 的内容，C++ 的 `Engine` 使用相同的模块选项。省略 `a100_cores` 或传空数组使用底层默认调度。

```json
{
  "asr": {"model": "sensevoice", "a100_cores": [0, 1, 2, 3]},
  "tts": {"model": "matcha_zh_en", "a100_cores": [4, 5, 6, 7]}
}
```

核心列表只影响该模型的 SpaceMiT EP 会话。CPU 阶段、CosyVoice 的 llama.cpp 阶段等仍按各自的配置执行。双语 `matcha_zh_en` 的 EP 支持取决于所链接的 TTS SDK 和编译时的 EP 版本。当前 Robotics 版要求 EP 至少为 2.0.8。K3 运行时会优先分配所选核心，资源冲突时可按请求的核数改用其他核心，无法保证独占。

### 使用需要推理服务的预设

`voicekit-cli asr models` 可列出本机 SDK 注册的所有 ASR 预设。先用 `info` 看参数。带 `endpoint` 的预设通过模型 SDK 访问已启动的 HTTP 服务，服务进程可以在本机。以下例子假设已在本机 18064 端口启动加载 Qwen3-ASR 的 llama-server。

```sh
voicekit-cli asr info --model qwen3-asr
voicekit-cli asr sample.wav --model qwen3-asr --endpoint http://127.0.0.1:18064/v1/chat/completions
```

`--model` 选择 SDK 预设，`--server-model` 覆盖请求中的模型名，`--timeout` 的单位为秒。这些参数也能通过 `asr set` 保存。使用 `--backend service` 时，由 voicekitd 的 `api.local.asr` 设置 `model`、`endpoint` 等字段，单次请求不能覆盖服务配置。

原生构建通过 `Preset(name)` 创建引擎配置。更新静态 SDK 并重新链接 VoiceKit 后，新增的预设会自动出现在 `models` 和 `x-models` 中。SDK 若新增独有字段，需要另外适配这些字段的参数说明和校验。未链接 SDK 的客户端构建返回空列表，仍可离线编辑通用配置，预设名以原生端校验为准。

## C++ 接入

```cmake
find_package(VoiceKit 0.2 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE VoiceKit::core)
```

```cpp
#include <voicekit/core.hpp>
voicekit::Engine engine("asr", {{"model", "sensevoice"}});
auto result = engine.recognize(voicekit::Audio::load("sample.wav").mono());
auto text = result.at("text").get<std::string>();
```

引擎持有模型，建议跨请求复用。每个并发流使用独立实例。`Audio` 使用归一化的交错 float 样本。参考 [文件识别](examples/simple_asr.cpp) 和 [独占声卡](examples/voice_session.cpp)。直接使用设备时链接 `VoiceKit::device`，构造 `VoiceSession` 后定期调用 `drain()`，使用非零且不复用的轮次 ID 调用 `say(id, text)` 或 `cancel(id)`。`wake()` 只产生来源为 `bus` 的事件。销毁会话会停止设备和工作线程。嵌入 `Server` 时让它独占会话的事件读取，并在会话之前析构。

## 安装与服务

在 K3 的包目录中执行以下命令。若已安装旧版拆分包，apt 会提示移除它们，原服务配置在升级时保留。

```sh
sudo apt install ./spacemit-voicekit_*_riscv64.deb
systemctl status voicekit.service
```

首次安装 `spacemit-voicekit` 会创建 `voicekit` 系统用户、组和 `/etc/voicekit/voicekit.json`。原生构建默认使用[本地配置](configs/local.json)，无需 Gateway。若需转发请求可改用 [Gateway 配置](configs/gateway.json)。升级保留已有配置。两种配置都只创建 `/run/voicekit/api.sock`，权限 0600，建议用 `sudo -u voicekit` 运行服务客户端。模型文件需对服务用户可读，用户自己的缓存和服务用户的缓存彼此独立。

### 选择推理后端

只启用需要的模块。例如下面的配置通过本地模型识别、合成语音，LLM 和 VAD 走 Gateway。删掉 `gateway` 后只有本地的两个模块可用。通过环境变量 `VOICEKIT_GATEWAY_KEY` 提供上游密钥。

```json
{
  "api": {
    "local": {
      "asr": {"model": "sensevoice", "language": "zh"},
      "tts": {"model": "matcha_zh_en", "threads": 2}
    },
    "gateway": "http://127.0.0.1:18790"
  }
}
```

- 显式配置的本地模块优先，失败时直接返回错误，音频不会自动转发。Gateway 提供 ASR、VAD、TTS 和 LLM。声纹只走本地，KWS 可选原生或原有的 Python 实现。
- 每个本地模块在第一次请求时加载，后续复用到 API 进程退出。HTTP 和 WebSocket 共用一个串行推理线程。提高 `max_inflight` 会允许多个请求等待处理，不会复制模型。设备会话保留独立的流式状态。同时启用 `audio` 和 `api.local` 的同一模型会额外占用内存。
- 声纹库由 `api.local.voiceprint.database` 指定绝对路径，客户端不能指定服务器文件。首次使用后服务持有该库的锁，请通过服务读写。只有 `api.voiceprint_write=true` 才允许注册、删除，打开组共享前请确认所有组成员都应有该权限。设备进程已加载的声纹库不会热更新。

接入 Omni Agent 时，以 [设备配置](configs/robot.json)（安装后在 `/usr/share/voicekit/robot.json`）为起点，按现场情况合并到 `/etc/voicekit/voicekit.json`。默认安装仍只开放推理接口。机器人配置把控制权授予 `omni-agent`，请先安装大脑并确认这个系统账号存在。在大脑的 `[plugins.voice]` 下设置 `provider = "voicekit"` 和 `group = "voicekit"`，服务启用时只给核心进程附加这个组。确认模型路径对 `voicekit` 可读、设备权限与通道映射正确后再检查并启动。

设备模式可先用 `sudo -H -u voicekit voicekitd --config /etc/voicekit/voicekit.json --prepare-audio` 逐个打开配置中的唤醒、VAD、ASR、TTS 和可选声纹模型。首次运行可能联网下载。该命令不打开声卡、不监听套接字，也不启动推理 API。仅检查配置继续使用 `--check`。

```sh
sudo -u voicekit voicekitd --check --config /etc/voicekit/voicekit.json
sudo systemctl restart voicekit.service
journalctl -u voicekit.service
```

`--check` 校验配置与账号，不加载模型或打开声卡。服务的 HOME 是 `/var/lib/voicekit`。没有 Gateway 时可以移除整个 `api` 节。启用设备后会创建 `/run/voicekit/voice.sock`，配置共享组时为 0660。`api.sock` 独立控制访问权限，`api.share_group=true` 才允许同组成员访问它。运行目录须为服务用户所有，不能允许组或其他用户写入。

### 设备协议 v1

每行一条 JSON，连接时先读 `hello.data.state`，然后按 `id` 匹配 `reply`。可见事件的 `seq` 在每个连接上连续递增，事件时间使用单调时钟纳秒。掉线后重连并重新读取状态，不重放旧指令。客户端可以直接运行 `voicekit-cli status`、`watch`、`say "导航已完成" notification` 或 `wake`。使用 `--socket PATH` 指定其他路径。

```json
{"v":1,"type":"cmd","id":1,"name":"say","args":{"text":"导航已完成","priority":"notification","ttl_ms":5000}}
```

- 按内核提供的 UID 和配置文件 `users` 授权。每个应用使用不同系统账号，客户端自报角色无效。`controller` 只有一个连接，负责机器人的 `wake`、识别事件及对话播报。运行中的机器人已占用该角色时，用单独的 `observer` 账号调试。
- `observer` 只读，可见识别文本。`reminder`、`notification` 和 `alert` 可提交权限内的播报，收到自己的轮次和服务健康事件。提醒 < 通知 < 对话 < 告警。对话遇到低优先级播放会打断并回复 `busy`，机器人可以稍后重试。告警可抢占对话。普通播报不会打开机器人的追问窗口。
- 队列最多 32 项，保留一个告警位置，每 UID 最多 8 项。等待有效期为 1–60000 ms，默认 5000 ms。断线撤销自己待播和在播的任务。`cancel` 可带 `turn_id` 和 `session_id`，只能取消本连接的任务。`turn.end` 表示完成、失败或中断。取消会清空待播音频并阻止迟到的合成结果进入声卡，正在执行的模型调用可能仍需返回。
- 唤醒来源是 `kws`、`hid` 或 `bus`。`asr.final` 含 `wake_id`、`speech_start_ns`、`raw_text`、`text`、`speaker`、`dropped`。`hearing.ok=false` 或断线时，机器人应立即按失去听力处理。只有采集与唤醒源均健康才恢复。
- `audio` 可配 16/48 kHz、输入输出设备、通道数、从 1 开始的 `speech_channel`，以及 `reference_channel`（0 为软件回采）。默认中档降噪、关闭 AGC。`wake_aliases` 可覆盖唤醒词的 ASR 别名。`asr_lead_ms` 与 `asr_tail_ms` 控制送给识别器的前后保留时长，以 32 ms 向上取整，默认保留 640 ms 预录和全部终点等待帧。改变端点会改变部分模型的识别文本，需用目标设备录音验证。

### 唤醒提示音和应用回调

整机应用可以在设备配置的 `audio` 中加入 `wake_ack`。省略时保持静音。下面的路径由应用准备，启动前请确认服务账号能读取该文件。

```json
{
  "wake": "kws",
  "wake_ack": {
    "file": "/var/lib/voicekit/.cache/models/assets/audio/006_im_here.wav",
    "gain_db": -12
  }
}
```

`file` 是本地音频文件的绝对路径，建议用 16 kHz 单声道 WAV。支持 8 至 48 kHz、最长 3 秒的短音，`gain_db` 允许 -40 至 0 dB。用 `voicekitd --check --config /etc/voicekit/voicekit.json` 检查文件。启动时会混成单声道、裁去尾部静音、按设备采样率重采样并应用播放限幅。唤醒时不读盘、不联网、不调用 TTS。

关键词和按键唤醒会打断旧播报、发送 `wake` 事件并播放已配置的提示音。总线指令 `wake` 不触发提示音。提示音期间继续收音和回声消除，`status.wake_ack_playing` 表示提示音正在播放。提示音不占用对话轮次，`cancel` 只取消对话播报。新的对话播报和告警可抢占提示音。实际音量、回声和边说边唤醒的效果需要在目标设备上验证。

应用可独立订阅 `wake`，例如控制灯光。把应用系统账号加入套接字所属组，在 `users` 中为它配置 `"wake_observer"`，保留原有的 `controller`。这个只读角色只能接收唤醒事件和查询简要状态，无法读取识别文本、发起唤醒或播报。

```cpp
#include <voicekit/client.hpp>
#include <iostream>

int main() {
    voicekit::observeWakes([](const nlohmann::json& hit) {
        if (hit.at("source") != "bus")
            std::cout << hit.at("wake_id") << " " << hit.value("keyword", "button") << std::endl;
        return true;  // Return false to unsubscribe.
    });
}
```

链接 `VoiceKit::client`。`observeWakes` 在调用方线程上阻塞读取独立连接，支持 `wake_observer` 和 `observer`。连接异常时抛出异常，应用自行决定何时重连。回调耗时只影响本订阅，积压过多时服务会断开该连接。事件保留 `source`、`wake_id` 和 `interrupted`。关键词检测器还可提供 `keyword`、`score`，分数含义由检测器决定。

换用兼容的 KWS 模型时，设置 `audio.kws.model_dir`、`audio.kws.keyword` 和所需的 `audio.wake_aliases`。替换检测引擎时，嵌入式 C++ 应用可以实现 [KeywordDetector](include/voicekit/session.hpp)，用 `VoiceSession(audio, std::move(detector))` 注入。输入为回声处理后的 16 kHz 单声道 float，`Feed` 应尽快返回，`receiving` 要反映真实的接收状态，`Stop` 返回前必须结束全部回调。自定义检测器自行管理模型和阈值，`audio.kws` 仅支持 `keyword` 供识别文本过滤使用。命中仍报告 `source=kws`。随包的 `voicekitd` 使用内置检测器，无需加载第三方代码。

### HTTP 和 WebSocket

以下示例需使用有权访问 `api.sock` 的用户。

```sh
curl --unix-socket /run/voicekit/api.sock http://localhost/v1/voice/capabilities
voicekit-cli asr --backend service sample.wav
voicekit-cli tts --backend service '你好' -o reply.wav
voicekit-cli voiceprint --backend service enroll alice enroll.wav
voicekit-cli voiceprint --backend service verify alice another.wav
voicekit-cli voiceprint --backend service list
voicekit-cli llm '你好'  # 需要 api.gateway
```

| POST 路径 | 输入 |
|---|---|
| `/v1/asr/recognize`、`/v1/vad/analyze` | multipart 文件 `file` |
| `/v1/tts/synthesize` | 本地使用 `{"text":"你好","response_format":"wav"}`，最多 2048 个字符。Gateway 使用上游 JSON |
| `/v1/llm/chat/completions` | Gateway JSON |
| `/v1/kws/detect` | `audio/pcm`，16 kHz 单声道 S16LE。配置 `api.local.kws` 或旧版 `api.kws_model_dir`，后者依赖 Python 的 `spacemit_kws`、NumPy |
| `/v1/voiceprint/enroll?name=alice`、`/v1/voiceprint/verify?name=alice`、`/v1/voiceprint/identify` | multipart 文件 `file`，16 kHz 单声道 |
| `/v1/voiceprint/list`、`/v1/voiceprint/remove?name=alice` | 空请求体 |

`GET /v1/voice/capabilities` 返回已配置的模式、后端映射 `backends` 和允许的声纹操作 `voiceprint_actions`，不探测模型文件或上游健康状态。C++ 的 `InferenceClient::speaker(action, name, file)` 使用相同协议。

声纹 WebSocket 请求使用 `mode="voiceprint"`，在起始帧中设置 `action` 和必要的 `name`。需要音频时沿用下面的 PCM 格式和结束帧，`list` 与 `remove` 无需发送音频。结果事件为 `voiceprint.final`。

WebSocket 连接 `/v1/voice/stream`。发送 `{"type":"start","mode":"transcribe","format":"pcm_s16le","rate":16000,"channels":1}`，收到 `accepted` 后发送二进制 PCM 帧，最后发 `{"type":"finish_input"}`，读取 `asr.final` 和 `done`。支持 `cancel`。当前按整句返回结果，不输出增量转写。单次输入上限 4 MiB，默认并发 1，可设置 `api.max_inflight` 为 1–8，HTTP 超额返回 429。API 不接收唤醒或设备控制指令。

## 在 Robotics SDK 中编译

在 K3 的 Robotics 工作区根目录运行以下命令。使用精简同步时，manifest 选择 `core,voicekit` 这两个组即可。

```sh
source build/envsetup.sh
lunch k3-com260-voicekit
m -C
output/staging/bin/voicekit-cli asr models
output/staging/bin/voicekit-cli tts info --model matcha_zh_en
```

也可在 SDK 根目录执行 `source build/envsetup.sh`，然后运行以下命令。首次使用 `--with-deps` 编译音频及五个语音模型组件，后续只改 VoiceKit 时用 `mm` 即可。SDK 将头文件和库安装到 `output/staging`。构建只需要模型 SDK，模型权重在推理时加载。

```sh
cd components/voice_kit
mm --with-deps
```

在 K3 上，Robotics 模式默认启用本地推理和双工音频。可选的 DOA 需要额外同步 `multimedia` 组，先在 `components/multimedia/audio_process/doa` 执行 `mm --with-deps`，再回到 `components/voice_kit` 执行 `mm -DVOICEKIT_DOA=ON`。需要模型 SDK 的新功能时应重新编译对应组件和 VoiceKit，确保头文件与静态库版本一致。

## 从源码独立编译

在 K3 上，`./scripts/build.sh` 会编译本地引擎、双工音频、CLI 和服务，运行测试后安装到当前仓库的 `build/k3/install/`。无需 `repo`、Debian 打包工具或 root 权限。需要 C++17、CMake、Python 3、Git、Meson、Ninja 和本机的 SpaceMiT 推理环境。以 Bianbu 4.0 为例，缺少开发依赖时可先安装以下包。

```sh
sudo apt install build-essential cmake pkgconf git ca-certificates curl python3 meson ninja-build \
  libasound2-dev libsamplerate0-dev portaudio19-dev libsndfile1-dev libfftw3-dev \
  libcurl4-openssl-dev nlohmann-json3-dev spacemit-onnxruntime llama.cpp-tools-spacemit espeak-ng
```

```sh
./scripts/build.sh
export PATH="$PWD/build/k3/install/bin:$PATH"
voicekit-cli asr models
voicekit-cli asr info
```

可整体移动 `build/k3/install/`，保留其中的相对路径。其他 CMake 工程配置时传入 `-DCMAKE_PREFIX_PATH=/path/to/install` 即可使用上面的 C++ 接口。运行仍需要兼容的系统动态库及推理所需的模型文件。

[依赖构建脚本](scripts/prepare-sdk.sh) 首次从 GitHub 的 `main` 拉取 audio 和五个语音组件，输出各组件的提交号，在 `build/k3/deps/` 下单独构建并复用源码。更新依赖时可另行准备指定版本的源码，并用下列方式选择其中一种构建路径。已有库优先于源码。请确保提供的库为 PIC 版本，且与头文件来自同一套构建。

```sh
# 使用已有 Robotics 工作区的组件源码
VOICEKIT_COMPONENTS_DIR=/path/to/robotics/components ./scripts/build.sh k3
# 直接使用已完成联合编译的 SDK，跳过六个组件的构建
VOICEKIT_SDK_PREFIX=/path/to/robotics/output/staging ./scripts/build.sh k3
```

已加载 Robotics 环境时默认复用 `SROBOTIS_OUTPUT_STAGING`。第三方依赖可能需要联网下载。可通过 `SROBOTIS_THIRDPARTY_CACHE` 指定缓存，通过 `CMAKE_BUILD_PARALLEL_LEVEL` 指定并行度，默认 4。若只需要直接推理，使用下文的 CMake 命令并指定 `-DVOICEKIT_DEVICE=OFF` 可跳过双工和 WebRTC。

### 不安装系统服务

直接调用 C++ 和本地 CLI 无需 Python 运行环境。要试用 HTTP 和 WebSocket，先准备 Python 3.11+ 和 [API 依赖](requirements.txt)，再用私有运行目录启动。保持服务终端运行，在另一终端通过 `--backend service --socket "$HOME/.local/state/voicekit/api.sock"` 调用 CLI。

```sh
python3 -m venv build/venv
build/venv/bin/python -m pip install -r requirements.txt
build/venv/bin/python - <<'PY'
import json, pathlib, sys
path = pathlib.Path.home() / ".local/state/voicekit"
path.mkdir(mode=0o700, parents=True, exist_ok=True)
cfg = json.loads(pathlib.Path("configs/local.json").read_text())
cfg["runtime"] = str(path)
cfg["api"]["python"] = sys.executable
cfg["api"]["local"]["voiceprint"]["database"] = str(path / "speakers.db")
pathlib.Path("build/service.json").write_text(json.dumps(cfg))
PY
build/k3/install/bin/voicekitd --config build/service.json
```

### 开发机客户端

在非 Linux riscv64 主机上，默认执行 `./scripts/build.sh client`。需要 CMake、C++17、Python 3、nlohmann-json、libcurl、libsndfile 和 pkg-config。产物位于 `build/client/install/`，包含客户端、配置管理和 Gateway 转发服务，不下载模型组件，不支持本地推理。

## 构建 Debian 包

在 K3 上准备上述原生依赖、`debhelper` 和 `dpkg-dev`，进入 VoiceKit 仓库执行 `./scripts/build.sh deb`。该命令调用 `dpkg-buildpackage -us -uc -b`，在上级目录生成一个 `spacemit-voicekit_<version>_riscv64.deb`。包内包含运行库、开发头文件、CMake 配置、CLI、服务和 systemd 单元。

[debian/rules](debian/rules) 强制启用本地引擎和双工。可以复用已编译库，也可以使用同一份依赖脚本从源码构建。发布构建建议复用经过验证的 SDK 或指定版本的组件源码。各组件无需单独出 DEB。

```sh
# 复用 ./scripts/build.sh k3 在本地构建的依赖
VOICEKIT_SDK_PREFIX="$PWD/build/k3/deps/sdk" ./scripts/build.sh deb
```

## 手动配置和测试

需要示例和录音回放测试时，指定已有的 SDK 前缀。WebRTC 默认由 Meson 构建，已有源码和构建目录时可同时指定 `WEBRTC_DIR` 和 `WEBRTC_BUILD_DIR`。

```sh
cmake -S . -B build-k3 -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr \
  -DCMAKE_PREFIX_PATH="$SDK_PREFIX" -DVOICEKIT_NATIVE=ON -DVOICEKIT_DEVICE=ON \
  -DVOICEKIT_EXAMPLES=ON -DVOICEKIT_REPLAY=ON
cmake --build build-k3 -j4
ctest --test-dir build-k3 --output-on-failure
```

设置 `ROBOT_BRAIN_SRC` 指向 `robot_brain/src` 可验证现有消费者。配置 CMake 时给 `Python3_EXECUTABLE` 指定安装了 [API 依赖](requirements.txt) 的 Python 3.11+，测试时设置 `VOICEKIT_TEST_API=1` 会额外跑 HTTP、WebSocket 和进程恢复。跨 UID 测试仅在 Linux root 下执行。

在备好五类模型的 K3 上，使用 `python3 tests/local_api.py build-k3 configs/local.json sample.wav wake.wav` 对比直接推理、服务 CLI 和 WebSocket。输入为 16 kHz 单声道 PCM16 WAV，第一段为普通讲话，第二段应包含唤醒词。测试使用独立目录和临时声纹库，合成结果按字节比对，需选择确定性音色。在空闲 K3 上给 ASR、TTS 配好不同的核心数组后，追加 `--check-a100` 可在两者预热后交替调用，通过 `/proc` 检查同一个服务进程里 A100 工作线程的 CPU 时间。

`build-k3/tests/session_replay wake.wav sample.wav KWS_MODEL_DIR [audio.json]` 只替换声卡回调，按 10 ms 回放两段 16 kHz 单声道录音并检查真实唤醒、识别、播报、取消、停止送帧与恢复。第一段需要包含“小进小进，你好”和尾部静音，第二段使用 SenseVoice 示例 zh.mp3 转 WAV，严格比对“开放时间早上9点至下午5点。”。最后一个可选文件只包含 `audio` 内部字段。配置 `wake_ack` 可检查提示音输出。配置文件名后可追加一个选项。

- `--split` 使用只含唤醒词和约一秒静音的第一段录音，检查第二段能否带上本次唤醒的 `wake_id`。
- `--inject` 用测试检测器替代第一段录音和内置 KWS，检查提示音期间开始说话、播报时再次唤醒。

这些回放无法验证扬声器到麦克风的真实回声路径。
