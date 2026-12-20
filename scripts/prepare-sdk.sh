#!/usr/bin/env bash
# Build only the native libraries consumed by VoiceKit. Never install into /usr.
set -euo pipefail

work=${1:?Usage: prepare-sdk.sh WORK_DIR}
mkdir -p "$work"
work=$(cd "$work" && pwd)
prefix="$work/sdk"
sources=${VOICEKIT_COMPONENTS_DIR:-}
jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-4}
export CMAKE_POLICY_VERSION_MINIMUM=${CMAKE_POLICY_VERSION_MINIMUM:-3.5}
export SROBOTIS_THIRDPARTY_CACHE=${SROBOTIS_THIRDPARTY_CACHE:-$work/thirdparty}
mkdir -p "$SROBOTIS_THIRDPARTY_CACHE"

component() {
    local path=$1 repo=$2
    shift 2
    local src=${sources:-$work/sources}/$path
    local dir="$work/obj/${path##*/}"
    if [[ ! -f "$src/CMakeLists.txt" ]]; then
        if [[ -n "$sources" ]]; then
            echo "Missing component: $src/CMakeLists.txt" >&2
            exit 1
        fi
        git clone --depth 1 --branch main "https://github.com/$repo.git" "$src"
    fi
    echo "Building $path from $src"
    if [[ -e "$src/.git" ]]; then
        git -C "$src" rev-parse HEAD
    fi
    cmake -S "$src" -B "$dir" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_PREFIX_PATH="$prefix" \
        -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
    cmake --build "$dir" --parallel "$jobs"
    cmake --install "$dir"
}

component multimedia/audio spacemit-robotics/audio -DAUDIO_BUILD_PYTHON=OFF -DAUDIO_BUILD_EXAMPLES=OFF
component model_zoo/asr spacemit-com/model-zoo-asr -DBUILD_STREAM_DEMO=OFF -DBUILD_PYTHON_BINDINGS=OFF
component model_zoo/tts spacemit-com/model-zoo-tts -DBUILD_STREAM_DEMO=OFF -DBUILD_SIMPLE_DEMO=OFF -DBUILD_PYTHON_BINDINGS=OFF
component model_zoo/kws spacemit-com/model-zoo-kws -DBUILD_KWS_EXAMPLES=OFF -DBUILD_KWS_PYTHON=OFF
component model_zoo/vad spacemit-com/model-zoo-vad -DBUILD_VAD_EXAMPLES=OFF -DBUILD_VAD_PYTHON=OFF
component model_zoo/voiceprint spacemit-com/model_zoo_voiceprint
