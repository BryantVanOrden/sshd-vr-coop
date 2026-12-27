cmake_minimum_required(VERSION 3.22)
project(SkyRecomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Meta Quest build (Gradle flavor `quest`): runtime/xr/xr.c, the OpenXR shell (screen mode: the game's picture on a virtual
# screen). OFF = the flat build, with none of it compiled in. The Khronos loader comes from the Gradle prefab package.
option(SKY_XR "OpenXR screen mode for Meta Quest (Android only)" OFF)
if (SKY_XR AND NOT ANDROID)
    message(WARNING "SKY_XR is Android-only: ignored")
    set(SKY_XR OFF)
endif()

if (ANDROID)
    add_compile_definitions(__ANDROID__ VK_USE_PLATFORM_ANDROID_KHR)
    add_compile_options(-fPIC -Wno-format -Wno-unused-parameter -Wno-unused-variable)
endif()

# Global includes
include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/hle
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/nvn
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/nvn/maxwell
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/nvn/vulkan
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/services
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/sshd/coop
    ${CMAKE_CURRENT_SOURCE_DIR}/sshd/plan
    ${CMAKE_CURRENT_SOURCE_DIR}/sshd/stream
    ${CMAKE_CURRENT_SOURCE_DIR}/sshd/kat
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui/backends
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/smaa
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/smaa/Textures
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xxhash
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vma/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL3/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/shaderc/include
)

# -------------------------------------------------------------
# Target 1: skygame (libskygame.so): the game code generated from the player's own exefs
# sshd-quest: SKY_GEN = the generated folder (AArch64 hosts: generated-aarch64, made with gen.py --simd asm); the
# flags are the Makefile's GENFLAGS (-O1, as on the PC: the generated code is huge); it links against libmain.so,
# whose runtime functions it calls (Android's linker resolves them in the already-loaded app library).
# -------------------------------------------------------------
set(SKY_GEN "${CMAKE_CURRENT_SOURCE_DIR}/generated-aarch64" CACHE PATH "generated game code folder")
file(GLOB GEN_SRC "${SKY_GEN}/main/*.c" "${SKY_GEN}/sdk/*.c" "${SKY_GEN}/subsdk0/*.c" "${SKY_GEN}/subsdk1/*.c")

set(SKYGAME_SOURCES
    tools/gamelib_entry.c
    tools/subsdk8_empty.c
)

if (GEN_SRC)
    list(APPEND SKYGAME_SOURCES ${GEN_SRC})
else()
    list(APPEND SKYGAME_SOURCES tools/skygame_stubs.c)
endif()

add_library(skygame SHARED ${SKYGAME_SOURCES})
set_target_properties(skygame PROPERTIES OUTPUT_NAME "skygame" EXCLUDE_FROM_ALL ON)
target_include_directories(skygame PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/runtime)

# GAMELIB_ID / ABI (runtime/gamelib.h): the Android runtime only loads game code generated with gen.py --dyn-base (the
# guest window moves; ABI 5, id ending "-dyn"), told apart by the tables' skygame_set_guest_base. Code generated without
# it gets the desktop's id and ABI 4, which the Android runtime refuses (and the desktop runtime refuses the other).
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/gamelib.h" SKY_ID_LINE REGEX "GAMELIB_DEFAULT_ID \"[0-9a-f]+-dyn\"")
string(REGEX MATCH "[0-9a-f]+-dyn" SKY_DYN_ID "${SKY_ID_LINE}")
string(REGEX REPLACE "-dyn$" "" SKY_FIXED_ID "${SKY_DYN_ID}")
set(SKY_DYN_GEN FALSE)
if (GEN_SRC AND EXISTS "${SKY_GEN}/main/main_table.c")
    file(STRINGS "${SKY_GEN}/main/main_table.c" SKY_DYN_LINE REGEX "skygame_set_guest_base" LIMIT_COUNT 1)
    if (SKY_DYN_LINE)
        set(SKY_DYN_GEN TRUE)
    endif()
endif()
if (SKY_DYN_GEN)
    set(SKYGAME_ID "${SKY_DYN_ID}")
    target_compile_definitions(skygame PRIVATE SKYGAME_DYN_BASE)
else()
    set(SKYGAME_ID "${SKY_FIXED_ID}")
endif()
message(STATUS "skygame: GAMELIB_ID ${SKYGAME_ID} (dyn-base game code: ${SKY_DYN_GEN})")
target_compile_definitions(skygame PRIVATE NDEBUG GAMELIB_ID="${SKYGAME_ID}")
# <library>.id next to it: what the runtime (and sshd/tools/push_android.sh) read without loading the library
file(WRITE "${CMAKE_BINARY_DIR}/skygame.id.txt" "${SKYGAME_ID}\n")
add_custom_command(TARGET skygame POST_BUILD
                   COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_BINARY_DIR}/skygame.id.txt" "$<TARGET_FILE:skygame>.id"
                   VERBATIM)
target_compile_options(skygame PRIVATE -O1 -g0 -fno-strict-aliasing -Wno-return-type -Wno-unused-label
                       -fvisibility=hidden -fPIC -w)

# -------------------------------------------------------------
# Target 2: main / skyrecomp (libmain.so / skyrecomp)
# -------------------------------------------------------------
file(GLOB RT_CORE_C CONFIGURE_DEPENDS
    "runtime/*.c"
    "runtime/hle/*.c"
    "runtime/services/*.c"
    "runtime/nvn/*.c"
    "runtime/nvn/maxwell/*.c"
    "runtime/nvn/vulkan/*.c"
    "runtime/xr/*.c"
    "runtime/coop/*.c"
    # sshd-quest: the standalone co-op / planner / stream / treadmill modules, used by runtime/coop/coop_sshd.c
    "sshd/coop/*.c"
    "sshd/plan/*.c"
    "sshd/stream/*.c"
    "sshd/kat/*.c"
)
file(GLOB RT_CORE_CPP CONFIGURE_DEPENDS
    "runtime/nvn/vulkan/*.cpp"
)

set(RT_CORE_SOURCES ${RT_CORE_C} ${RT_CORE_CPP})  # (sshd-quest: no nsp_extract.c, see runtime/nsp_extract.h)

if (ANDROID OR CMAKE_SYSTEM_NAME MATCHES "Linux")
    list(APPEND RT_CORE_SOURCES "runtime/platform/linux.c")
elseif (WIN32)
    list(APPEND RT_CORE_SOURCES "runtime/platform/windows.c")
elseif (APPLE)
    list(APPEND RT_CORE_SOURCES "runtime/platform/macos.c")
endif()

file(GLOB UI_MM CONFIGURE_DEPENDS "runtime/ui/*.mm")
file(GLOB UI_CPP CONFIGURE_DEPENDS "runtime/ui/*.cpp")
set(UI_SOURCES ${UI_MM} ${UI_CPP})
set_source_files_properties(${UI_MM} PROPERTIES LANGUAGE CXX)

set(IMGUI_SOURCES
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_sdl3.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp
)

set(ALL_MAIN_SOURCES
    ${RT_CORE_SOURCES}
    ${UI_SOURCES}
    ${IMGUI_SOURCES}
)

if (ANDROID)
    # sshd-quest: SDL3, shaderc and FFmpeg built from source by android/deps/build_deps.sh and build_ffmpeg.sh, never
    # the Android fork's prebuilt binaries. SKY_ANDROID_DEPS = that out/ folder (include/, lib/).
    set(SKY_ANDROID_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/android/deps/out" CACHE PATH "Android deps prefix")
    include_directories(BEFORE ${SKY_ANDROID_DEPS}/include ${SKY_ANDROID_DEPS}/volk)
    add_compile_definitions(SKY_USE_VOLK VK_NO_PROTOTYPES IMGUI_IMPL_VULKAN_USE_VOLK)
    list(APPEND ALL_MAIN_SOURCES ${SKY_ANDROID_DEPS}/volk/volk.c)
    add_library(SDL3_imported SHARED IMPORTED)
    set_target_properties(SDL3_imported PROPERTIES IMPORTED_LOCATION "${SKY_ANDROID_DEPS}/lib/libSDL3.so")
    add_library(shaderc_imported SHARED IMPORTED)
    set_target_properties(shaderc_imported PROPERTIES IMPORTED_LOCATION "${SKY_ANDROID_DEPS}/lib/libshaderc_shared.so")
    foreach(av avformat avcodec avutil swscale)
        add_library(${av}_imported SHARED IMPORTED)
        set_target_properties(${av}_imported PROPERTIES IMPORTED_LOCATION "${SKY_ANDROID_DEPS}/lib/lib${av}.so")
    endforeach()

    add_library(main SHARED ${ALL_MAIN_SOURCES})
    # the film's picture conversions run per 1080p frame; the debug APK builds at -O0, which plays it at a fifth of its speed
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/runtime/hle/movie.c PROPERTIES COMPILE_OPTIONS -O2)
    set_target_properties(main PROPERTIES OUTPUT_NAME "main")
    add_library(skyrecomp ALIAS main)

    find_library(LOG_LIB log)
    find_library(ANDROID_LIB android)
    find_library(VULKAN_LIB vulkan)
    find_library(DL_LIB dl)
    find_library(M_LIB m)

    target_link_libraries(main PRIVATE
        SDL3_imported
        shaderc_imported
        avformat_imported avcodec_imported avutil_imported swscale_imported
        ${VULKAN_LIB}
        ${LOG_LIB}
        ${ANDROID_LIB}
        ${DL_LIB}
        ${M_LIB}
    )

    if (SKY_XR)
        find_package(OpenXR REQUIRED CONFIG)
        target_compile_definitions(main PRIVATE SKY_XR=1 XR_USE_PLATFORM_ANDROID XR_USE_GRAPHICS_API_VULKAN)
        target_link_libraries(main PRIVATE OpenXR::openxr_loader)
        # the stream client (runtime/xr/xr_client.c): NDK MediaCodec decode of the compute host's H.265
        target_sources(main PRIVATE runtime/platform/android_codec.c runtime/platform/android_decode.c)
        target_link_libraries(main PRIVATE mediandk)
        # game audio from the compute (runtime/xr/xr_stream_audio.c): libopus.a of the Android deps (include/opus is already on the include path)
        if (EXISTS "${SKY_ANDROID_DEPS}/lib/libopus.a")
            target_compile_definitions(main PRIVATE SSHD_HAVE_OPUS=1)
            target_link_libraries(main PRIVATE "${SKY_ANDROID_DEPS}/lib/libopus.a")
        else()
            message(WARNING "SKY_XR: no libopus.a in ${SKY_ANDROID_DEPS}/lib: the stream client plays no audio")
        endif()
        message(STATUS "SKY_XR: OpenXR screen mode (Quest)")
    endif()

    if (NOT SKY_XR)
        # the phone as a compute stream host (LARECOMP_SSHD_STREAM=host, runtime/xr/xr_stream_win.c + xr_stream_android.c): NDK MediaCodec HEVC encode of the stereo pairs,
        # Opus audio. Inactive unless that switch is set (sshd.env).
        target_compile_definitions(main PRIVATE SSHD_STREAM_HOST=1)
        target_sources(main PRIVATE runtime/platform/android_codec.c)
        target_link_libraries(main PRIVATE mediandk)
        if (EXISTS "${SKY_ANDROID_DEPS}/lib/libopus.a")
            target_compile_definitions(main PRIVATE SSHD_HAVE_OPUS=1)
            target_link_libraries(main PRIVATE "${SKY_ANDROID_DEPS}/lib/libopus.a")
        else()
            message(WARNING "stream host: no libopus.a in ${SKY_ANDROID_DEPS}/lib: no game audio over the stream")
        endif()
    endif()

    # The runtime is optimized in every APK, the debug ones we install too: without this libmain (renderer, xr, coop) is compiled at -O0 there. As the PC build
    # (Makefile RTFLAGS: -O2 -fno-strict-aliasing; the code reads guest memory through any type). No NDEBUG: asserts stay. The game code (skygame) keeps its own -O1.
    target_compile_options(main PRIVATE -O2 -fno-strict-aliasing)
    target_link_options(main PRIVATE -Wl,-z,nostart-stop-gc)
    target_link_libraries(skygame PRIVATE main)
else()
    add_executable(skyrecomp ${ALL_MAIN_SOURCES})
endif()
