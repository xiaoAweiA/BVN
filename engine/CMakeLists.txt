cmake_minimum_required(VERSION 3.20)
project(bvn_native LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The desktop host requires Windows, Direct3D 11 and XAudio2.")
endif()
set(BVN_PLAYER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "Release player directory")
set(BVN_PGO_STEP "" CACHE STRING "MSVC player profiling phase (see tools/build_player.py)")
set_property(CACHE BVN_PGO_STEP PROPERTY STRINGS "" GENPROFILE USEPROFILE)
if(NOT BVN_PGO_STEP STREQUAL "")
    if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT BVN_PGO_STEP MATCHES "^(GENPROFILE|USEPROFILE)$")
        message(FATAL_ERROR "Player profiling needs MSVC x64 and GENPROFILE or USEPROFILE.")
    endif()
    get_filename_component(player_root "${CMAKE_CURRENT_SOURCE_DIR}/.." REALPATH)
    get_filename_component(player_dir "${BVN_PLAYER_DIR}" REALPATH)
    if(NOT BVN_PLAYER_DIR OR player_dir STREQUAL player_root)
        message(FATAL_ERROR "For profiling use a separate BVN_PLAYER_DIR.")
    endif()
    string(REPLACE "/Ob2" "/Ob3" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
endif()

# Bundled decoders. License notices live alongside the source.
add_library(bvn_zlib STATIC
    third_party/zlib/adler32.c
    third_party/zlib/crc32.c
    third_party/zlib/compress.c
    third_party/zlib/deflate.c
    third_party/zlib/trees.c
    third_party/zlib/inflate.c
    third_party/zlib/inffast.c
    third_party/zlib/inftrees.c
    third_party/zlib/zutil.c
)
target_include_directories(bvn_zlib PUBLIC third_party/zlib)
if(MSVC)
    target_compile_options(bvn_zlib PRIVATE /W0)
endif()
add_library(bvn_lzma STATIC
    third_party/lzma/LzmaDec.c
)
target_include_directories(bvn_lzma PUBLIC third_party/lzma)
if(MSVC)
    target_compile_options(bvn_lzma PRIVATE /W0)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /W3 /permissive- /EHsc)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# Runtime libraries. The original AS3 document owns combat and scene changes.
add_library(bvn_core
    src/json.cpp
    src/swf_reader.cpp
    src/slot_traits.cpp
    src/swf_timeline.cpp
    src/swf_morph.cpp
)
target_include_directories(bvn_core PUBLIC include)
target_link_libraries(bvn_core PUBLIC bvn_zlib bvn_lzma)

# 原生 AS3 运行时（C++）+ AOT 模块加载器（ELF64 对象重定位）
add_library(bvn_as3rt STATIC runtime/as3rt_cpp.cpp)
target_include_directories(bvn_as3rt PUBLIC include)
# 图形资源包显示树（SWF 烘焙数据 → 绘制叶子展开）
add_library(bvn_gfx STATIC
    src/gfx.cpp
    src/json.cpp
    src/texture_cache.cpp
    src/texture_coverage.cpp
    src/texture_transfer.cpp
    src/atlas_storage.cpp
    src/local_cache.cpp
    src/texture_bundle.cpp
)
target_include_directories(bvn_gfx PUBLIC include)
target_link_libraries(bvn_gfx PUBLIC bvn_zlib cabinet)

add_library(bvn_display STATIC
    host/game/obvn_lifetime.cpp
    host/display/display.cpp
    host/events/flash_pointer.cpp
    host/flash/flash_api.cpp
    host/flash/flash_api_extra.cpp
    host/flash/flash_api_extra2.cpp
    host/io/flash_api_loader.cpp
    host/io/flash_api_net.cpp
    host/mods/mod_assets.cpp
    host/mods/mod_audio.cpp
    host/mods/mod_particles.cpp
    host/mods/mod_effects.cpp
    host/io/flash_loader_info.cpp
    host/io/flash_io.cpp
    host/io/flash_url.cpp
    host/display/flash_matrix3d.cpp
    host/display/flash_transform.cpp
    host/flash/flash_datetime_regex.cpp
    host/display/movie_scenes.cpp
    host/drawing/flash_bitmap.cpp
    host/game/obvn_game.cpp
    host/game/obvn_catalog.cpp
    host/game/obvn_settings.cpp
    host/media/audio.cpp
    host/media/audio_decode.cpp
    host/media/flash_audio.cpp
    host/drawing/flash_canvas.cpp
    host/drawing/flash_text.cpp
    host/drawing/flash_graphics.cpp
    host/drawing/flash_pixels.cpp
    host/drawing/flash_bitmap_fill.cpp
    host/drawing/flash_filters.cpp
    host/drawing/filter_kernel.cpp
    host/media/flash_video.cpp
    host/io/flash_amf.cpp
    host/flash/flash_platform.cpp
    host/app/player_options.cpp
)
target_link_libraries(bvn_display PUBLIC bvn_core bvn_as3rt bvn_gfx d2d1 dwrite windowscodecs ole32 xaudio2 xinput9_1_0 bcrypt icu)
target_include_directories(bvn_display PUBLIC host include)
if(MSVC)
    target_compile_definitions(bvn_display PRIVATE NOMINMAX)
    target_compile_options(bvn_display PRIVATE /MP4)
endif()

add_library(bvn_render STATIC
    host/render/d3d11_renderer.cpp
    host/render/atlas_uploads.cpp
    host/render/render_cmd.cpp
    host/render/host_font.cpp
)
# Generate the bytecode once. The player never compiles a material during play.
add_executable(bvn_compile_shaders ../tools/native/compile_shaders.cpp)
target_link_libraries(bvn_compile_shaders PRIVATE d3dcompiler)
set(SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/host/render/shaders")
set(SHADER_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_shaders.hpp")
add_custom_command(OUTPUT "${SHADER_HEADER}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
    COMMAND bvn_compile_shaders "${SHADER_DIR}/sprite2d_vs.hlsl"
            "${SHADER_DIR}/sprite2d_ps.hlsl" "${SHADER_HEADER}"
    DEPENDS bvn_compile_shaders "${SHADER_DIR}/sprite2d_vs.hlsl" "${SHADER_DIR}/sprite2d_ps.hlsl"
    VERBATIM)
target_sources(bvn_render PRIVATE "${SHADER_HEADER}")
target_include_directories(bvn_render PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(bvn_render PUBLIC host include)
target_link_libraries(bvn_render PUBLIC bvn_display bvn_gfx bvn_core bvn_as3rt d3d11 dxgi windowscodecs ole32 user32 gdi32)
if(MSVC)
    target_compile_definitions(bvn_render PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# One desktop player. Import tools remain under the build directory.
add_executable(bvn_host WIN32
    host/host_main.cpp
    host/mods/mod_launcher.cpp
    host/app/stress.cpp
    host/app/swf_stage.cpp
)
set_target_properties(bvn_host PROPERTIES
    OUTPUT_NAME_RELEASE "BVN"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${BVN_PLAYER_DIR}"
    PDB_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_BINARY_DIR}/Release"
)
target_include_directories(bvn_host PRIVATE host)
target_link_libraries(bvn_host PRIVATE bvn_render)
if(MSVC)
    target_compile_definitions(bvn_host PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_options(bvn_host PRIVATE "/STACK:33554432")
    if(NOT BVN_PGO_STEP STREQUAL "")
        foreach(t IN ITEMS bvn_as3rt bvn_display bvn_core bvn_render bvn_host)
            set_property(TARGET ${t} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
            target_compile_options(${t} PRIVATE "$<$<CONFIG:Release>:/Gy;/Gw>")
        endforeach()
        # LINK reads BVN.pgd and BVN!*.pgc alongside the executable.
        target_link_options(bvn_host PRIVATE "$<$<CONFIG:Release>:/LTCG;/${BVN_PGO_STEP}>")
    endif()
endif()

# 导入期工具：WIC JPEG 解码 → RGBA（gfx 烘焙用）
add_library(bvn_bitmap_bake SHARED ../tools/native/bitmap_bake.cpp)
target_link_libraries(bvn_bitmap_bake PRIVATE ole32 windowscodecs)
add_executable(bvn_imgtool ../tools/native/bvn_imgtool.cpp)
target_link_libraries(bvn_imgtool PRIVATE ole32 windowscodecs)
if(MSVC)
    target_compile_definitions(bvn_imgtool PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(bvn_pack_textures ../tools/native/texture_cache.cpp)
target_link_libraries(bvn_pack_textures PRIVATE bvn_gfx windowscodecs ole32)
