# SPDX-License-Identifier: Apache-2.0
include(FetchContent)

# Third-party notices shipped with exported games: the license text of everything linked into the
# player, collected at configure time from the pinned dependency sources and embedded in the binary.
set(_notices_txt "${CMAKE_CURRENT_BINARY_DIR}/THIRD_PARTY_NOTICES.txt")
file(WRITE ${_notices_txt}
    "Third-party software in this game (Gamut engine runtime)\n"
    "=========================================================\n\n"
    "This game was made with Gamut, licensed under the Apache License 2.0.\n"
    "The runtime includes the following third-party components.\n")
function(gamut_add_notice title file)
    if(EXISTS "${file}")
        file(READ "${file}" _text)
        file(APPEND ${_notices_txt} "\n------------------------------------------------------------\n${title}\n------------------------------------------------------------\n${_text}\n")
    else()
        file(APPEND ${_notices_txt} "\n------------------------------------------------------------\n${title}\n------------------------------------------------------------\n(license file not available in this build: ${file})\n")
    endif()
endfunction()
foreach(dep sdl3 luau joltphysics box2d recastnavigation enet monocypher noise_c zstd libdeflate miniaudio glslang spirv_cross bc7enc_rdo astcenc meshoptimizer draco libwebp basisu xatlas vhacd harfbuzz sheenbidi)
    FetchContent_GetProperties(${dep})
endforeach()
gamut_add_notice("Gamut (Apache-2.0)" "${PROJECT_SOURCE_DIR}/LICENSE")
if(sdl3_SOURCE_DIR)
    gamut_add_notice("SDL3 3.4.22 (zlib)" "${sdl3_SOURCE_DIR}/LICENSE.txt")
else()
    file(APPEND ${_notices_txt} "\n------------------------------------------------------------\nSDL3 (zlib)\n------------------------------------------------------------\nSystem-provided SDL3; see its distribution for the license text.\n")
endif()
gamut_add_notice("Humanoit spectral skin model, adapted (MIT)" "${PROJECT_SOURCE_DIR}/third_party/humanoit/LICENSE")
gamut_add_notice("Momentum Human Rig (MHR) v1.2.2 data in MIMIC Human bodies, modified (Apache-2.0)" "${PROJECT_SOURCE_DIR}/third_party/mhr/LICENSE")
gamut_add_notice("MIMIC Human: MHR notice of modifications" "${PROJECT_SOURCE_DIR}/third_party/mhr/NOTICE")
gamut_add_notice("GNM v4.0 head data in GNM Head, modified (Apache-2.0)" "${PROJECT_SOURCE_DIR}/third_party/gnm/LICENSE")
gamut_add_notice("GNM Head: GNM notice of modifications" "${PROJECT_SOURCE_DIR}/third_party/gnm/NOTICE")
gamut_add_notice("Luau 0.747 (MIT)" "${luau_SOURCE_DIR}/LICENSE.txt")
gamut_add_notice("Lua 5.1 (MIT, included in Luau)" "${luau_SOURCE_DIR}/lua_LICENSE.txt")
gamut_add_notice("Jolt Physics 5.7.0 (MIT)" "${joltphysics_SOURCE_DIR}/LICENSE")
gamut_add_notice("Box2D 3.2.0 (MIT)" "${box2d_SOURCE_DIR}/LICENSE")
gamut_add_notice("Recast & Detour 1.6.0 (zlib)" "${recastnavigation_SOURCE_DIR}/License.txt")
gamut_add_notice("ENet 1.3.18 (MIT)" "${enet_SOURCE_DIR}/LICENSE")
gamut_add_notice("Monocypher 4.0.3 (CC0-1.0, alternatively BSD-2-Clause)" "${monocypher_SOURCE_DIR}/LICENCE.md")
gamut_add_notice("noise-c cfe25410 (MIT)" "${noise_c_SOURCE_DIR}/COPYING")
gamut_add_notice("Zstandard 1.6.0 (BSD-3-Clause)" "${zstd_SOURCE_DIR}/LICENSE")
gamut_add_notice("libdeflate 1.27 (MIT)" "${libdeflate_SOURCE_DIR}/COPYING")
gamut_add_notice("miniaudio 0.11.26 (public domain or MIT-0)" "${miniaudio_SOURCE_DIR}/LICENSE")
gamut_add_notice("glslang 16.6.0 (BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0)" "${glslang_SOURCE_DIR}/LICENSE.txt")
gamut_add_notice("SPIRV-Cross vulkan-sdk-1.4.363.0 (Apache-2.0)" "${spirv_cross_SOURCE_DIR}/LICENSE")
gamut_add_notice("bc7enc_rdo b9438627 (MIT, alternatively public domain)" "${bc7enc_rdo_SOURCE_DIR}/LICENSE")
gamut_add_notice("Arm ASTC Encoder 5.7.1 (Apache-2.0)" "${astcenc_SOURCE_DIR}/LICENSE.txt")
gamut_add_notice("meshoptimizer 1.3 (MIT)" "${meshoptimizer_SOURCE_DIR}/LICENSE.md")
gamut_add_notice("Draco 1.5.9 decoder (Apache-2.0)" "${draco_SOURCE_DIR}/LICENSE")
gamut_add_notice("libwebp 1.6.0 decoder (BSD-3-Clause)" "${libwebp_SOURCE_DIR}/COPYING")
gamut_add_notice("libwebp: additional IP rights grant (patents)" "${libwebp_SOURCE_DIR}/PATENTS")
gamut_add_notice("Basis Universal v2_50 transcoder (Apache-2.0)" "${basisu_SOURCE_DIR}/LICENSE")
gamut_add_notice("xatlas f700c779 (MIT)" "${xatlas_SOURCE_DIR}/LICENSE")
gamut_add_notice("V-HACD 4.1.0 (BSD-3-Clause)" "${vhacd_SOURCE_DIR}/LICENSE")
gamut_add_notice("NVIDIA FLIP d3ab02a (BSD-3-Clause)" "${PROJECT_SOURCE_DIR}/third_party/flip/LICENSE")
gamut_add_notice("stb (stb_image, stb_image_write, stb_truetype; MIT or public domain)" "${PROJECT_SOURCE_DIR}/third_party/stb/LICENSE")
file(APPEND ${_notices_txt} "\nstb_vorbis (bundled with miniaudio, MIT or public domain): Copyright (c) 2017 Sean Barrett.\n")
gamut_add_notice("cgltf 1.15 (MIT)" "${PROJECT_SOURCE_DIR}/third_party/cgltf/LICENSE")
gamut_add_notice("Dear ImGui 1.93.0 (MIT)" "${PROJECT_SOURCE_DIR}/third_party/imgui/LICENSE.txt")
gamut_add_notice("Inter font 5.2.8 (SIL Open Font License 1.1)" "${PROJECT_SOURCE_DIR}/third_party/fonts/inter/LICENSE.txt")
gamut_add_notice("HarfBuzz 15.2.0 (MIT)" "${harfbuzz_SOURCE_DIR}/COPYING")
gamut_add_notice("SheenBidi 3.0.0 (Apache-2.0)" "${sheenbidi_SOURCE_DIR}/LICENSE")
gamut_add_notice("Noto Sans Bengali 3.011 (SIL Open Font License 1.1)" "${PROJECT_SOURCE_DIR}/third_party/fonts/noto/OFL-Bengali.txt")
gamut_add_notice("Noto Sans Arabic 2.013 (SIL Open Font License 1.1)" "${PROJECT_SOURCE_DIR}/third_party/fonts/noto/OFL-Arabic.txt")

file(READ ${_notices_txt} _hex HEX)
string(LENGTH "${_hex}" _hex_len)
math(EXPR _bytes "${_hex_len} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _array "${_hex}")
set(_notices_cpp "${CMAKE_CURRENT_BINARY_DIR}/notices.cpp")
file(WRITE ${_notices_cpp}.tmp
    "// Generated by engine/player/CMakeLists.txt from the dependency license files. Do not edit.\n"
    "#include \"gamut/player/export.hpp\"\n"
    "namespace {\nconst unsigned char kNotices[] = {${_array}0x00};\n}\n"
    "std::string_view gamut::player::third_party_notices() noexcept {\n"
    "    return {reinterpret_cast<const char*>(kNotices), ${_bytes}};\n}\n")
file(COPY_FILE ${_notices_cpp}.tmp ${_notices_cpp} ONLY_IF_DIFFERENT)

gamut_add_module(player
    SOURCES
        src/player.cpp
        src/dev_console.cpp
        src/icon.cpp
        src/video.cpp
        src/bundle.cpp
        src/export.cpp
        src/export_presets.cpp
        src/release_signing.cpp
        src/cross_export.cpp
        src/validate.cpp
        src/procedural_graphs.cpp
        src/migrate.cpp
        src/diagnostics.cpp
        src/mobile.cpp
        src/bake_lighting.cpp
        ${_notices_cpp}
    DEPS GAMUT::Runtime GAMUT::Project GAMUT::Gameplay GAMUT::Script GAMUT::Platform GAMUT::Audio GAMUT::Net GAMUT::Plugin GAMUT::World GAMUT::Xr)
