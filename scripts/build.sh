#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
mode=${1:-}
if [[ -z "$mode" ]]; then
    mode=client
    if [[ $(uname -s)-$(uname -m) == Linux-riscv64 ]]; then mode=k3; fi
fi
if [[ $# -gt 1 || ! "$mode" =~ ^(client|k3|deb)$ ]]; then
    echo "Usage: ./scripts/build.sh [client|k3|deb]"
    echo "  client  CLI, clients and gateway service without local models (host default)"
    echo "  k3      Native speech and duplex audio (Linux riscv64 default)"
    echo "  deb     Build one spacemit-voicekit package on K3"
    echo "Optional: VOICEKIT_SDK_PREFIX, VOICEKIT_COMPONENTS_DIR, CMAKE_BUILD_PARALLEL_LEVEL"
    if [[ "$mode" == --help || "$mode" == -h ]]; then exit 0; fi
    exit 2
fi

jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-4}
if [[ ! "$jobs" =~ ^[1-9][0-9]*$ ]]; then
    echo "CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer" >&2
    exit 2
fi
export CMAKE_BUILD_PARALLEL_LEVEL="$jobs"
sdk=${VOICEKIT_SDK_PREFIX:-${SROBOTIS_OUTPUT_STAGING:-}}
if [[ "$mode" != client && -n "$sdk" ]]; then
    sdk=$(cd "$sdk" && pwd)
    export VOICEKIT_SDK_PREFIX="$sdk"
fi
if [[ "$mode" == deb ]]; then
    exec dpkg-buildpackage -us -uc -b -j"$jobs"
fi

work="$PWD/build/$mode"
echo "VoiceKit build: $mode"
options=(-DVOICEKIT_NATIVE=OFF -DVOICEKIT_DEVICE=OFF)
if [[ "$mode" == k3 ]]; then
    if [[ -z "$sdk" ]]; then
        ./scripts/prepare-sdk.sh "$work/deps"
        sdk="$work/deps/sdk"
    fi
    options=(-DVOICEKIT_NATIVE=ON -DVOICEKIT_DEVICE=ON "-DCMAKE_PREFIX_PATH=$sdk")
fi
cmake -S . -B "$work/obj" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
    -DCMAKE_INSTALL_PREFIX="$work/install" -DCMAKE_INSTALL_LIBDIR=lib "${options[@]}"
cmake --build "$work/obj" --parallel "$jobs"
ctest --test-dir "$work/obj" --output-on-failure
cmake --install "$work/obj"
echo "VoiceKit installed in $work/install"
echo "Try $work/install/bin/voicekit-cli asr info"
