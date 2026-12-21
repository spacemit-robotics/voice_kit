include(CheckCXXSourceCompiles)
foreach(mod asr vad kws tts vp)
    find_path(VK_${mod}_HEADERS ${mod}_service.h PATH_SUFFIXES ${mod} voiceprint REQUIRED)
    target_include_directories(voicekit_core SYSTEM PRIVATE "${VK_${mod}_HEADERS}")
endforeach()
set(CMAKE_REQUIRED_FLAGS "-Wno-unused-parameter")
set(CMAKE_REQUIRED_INCLUDES "${VK_asr_HEADERS};${VK_tts_HEADERS}")
check_cxx_source_compiles("#include <asr_service.h>
int main(){return sizeof(SpacemiT::AsrConfig::num_threads);}" VK_ASR_THREADS)
check_cxx_source_compiles("#include <tts_service.h>
int main(){return sizeof(SpacemiT::TtsConfig::voice_profile_path);}" VK_TTS_PROFILES)
check_cxx_source_compiles("#include <tts_service.h>
int main(){return sizeof(decltype(&SpacemiT::TtsEngineResult::GetChannels));}" VK_TTS_CHANNELS)
check_cxx_source_compiles("#include <tts_service.h>
int main(){return sizeof(SpacemiT::TtsConfig::endpoint);}" VK_TTS_ENDPOINT)
check_cxx_source_compiles("#include <asr_service.h>
int main(){return sizeof(SpacemiT::AsrConfig::a100_cores) +
    sizeof(decltype(&SpacemiT::AsrConfig::SupportsA100Cores));}" VK_ASR_A100_CORES)
check_cxx_source_compiles("#include <tts_service.h>
int main(){return sizeof(SpacemiT::TtsConfig::a100_cores) +
    sizeof(decltype(&SpacemiT::TtsConfig::SupportsA100Cores));}" VK_TTS_A100_CORES)
unset(CMAKE_REQUIRED_INCLUDES)
unset(CMAKE_REQUIRED_FLAGS)
target_compile_definitions(voicekit_core PUBLIC VK_NATIVE)
foreach(feature VK_ASR_THREADS VK_TTS_PROFILES VK_TTS_CHANNELS VK_TTS_ENDPOINT VK_ASR_A100_CORES VK_TTS_A100_CORES)
    if(${feature})
        target_compile_definitions(voicekit_core PRIVATE ${feature})
    endif()
endforeach()

# The SDK ships static archives, including self-registering voiceprint backends.
foreach(lib asr sensevoice zipformer vad silero_vad kws tts voiceprint kaldi-native-fbank-core kissfft-float onnxruntime fftw3f)
    find_library(VK_${lib}_LIB NAMES ${lib} REQUIRED)
    if(lib STREQUAL "voiceprint")
        if(APPLE)
            target_link_libraries(voicekit_core PRIVATE "-Wl,-force_load,${VK_voiceprint_LIB}")
        else()
            target_link_libraries(voicekit_core PRIVATE "-Wl,--whole-archive" "${VK_voiceprint_LIB}" "-Wl,--no-whole-archive")
        endif()
    else()
        target_link_libraries(voicekit_core PRIVATE "${VK_${lib}_LIB}")
    endif()
endforeach()
foreach(lib kaldifst_core kaldifst_fst sentencepiece spacemit_ep llama ggml mtmd ggml-base fftw3)
    find_library(VK_${lib}_LIB NAMES ${lib})
    if(VK_${lib}_LIB)
        target_link_libraries(voicekit_core PRIVATE "${VK_${lib}_LIB}")
    endif()
endforeach()
target_link_libraries(voicekit_core PRIVATE PkgConfig::SNDFILE CURL::libcurl)
if(UNIX AND NOT APPLE)
    target_link_options(voicekit_core PRIVATE -Wl,-z,defs -Wl,--exclude-libs,ALL)
endif()
