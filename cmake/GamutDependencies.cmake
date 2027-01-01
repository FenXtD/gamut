# SPDX-License-Identifier: Apache-2.0
# Pinned third-party dependencies. Every entry is recorded in docs/THIRD_PARTY_AND_LICENSES.md.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

option(GAMUT_USE_SYSTEM_SDL "Use an installed SDL3 instead of the pinned source release" OFF)
# ADR-0500: SDL 3.6's GPU timestamp queries, before 3.6.0 is released. Opt-in, for profiling
# builds and the CI timing lane only; release builds stay on the pinned stable SDL.
option(GAMUT_SDL_PREVIEW "Build against the pinned SDL 3.6 preview (GPU pass timings)" OFF)

function(gamut_fetch_sdl3)
    if(TARGET SDL3::SDL3)
        return()
    endif()
    if(GAMUT_USE_SYSTEM_SDL)
        find_package(SDL3 3.2 REQUIRED CONFIG)
        return()
    endif()
    # Android: a shared libSDL3.so, which SDLActivity loads before the game's libmain.so and
    # whose JNI entry points must stay exported (a static archive would drop them). Elsewhere static.
    if(ANDROID)
        set(SDL_SHARED ON CACHE BOOL "" FORCE)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    else()
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
    endif()
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
    if(GAMUT_SDL_PREVIEW)
        # SDL3 3.5.2, the 3.6 beta preview (zlib). https://github.com/libsdl-org/SDL/releases/tag/preview-3.5.2
        FetchContent_Declare(SDL3
            URL https://github.com/libsdl-org/SDL/releases/download/preview-3.5.2/SDL3-3.5.2.tar.gz
            URL_HASH SHA256=344e93814dc2cb5b64af5f7e5c239e6e20330c088f921a1813bb863ac4c43350
            DOWNLOAD_EXTRACT_TIMESTAMP ON
            EXCLUDE_FROM_ALL SYSTEM)
    else()
    # SDL3 3.4.22 (zlib). https://github.com/libsdl-org/SDL/releases/tag/release-3.4.22
    FetchContent_Declare(SDL3
        URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.tar.gz
        URL_HASH SHA256=60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL SYSTEM)
    endif()
    FetchContent_MakeAvailable(SDL3)
    if(NOT TARGET SDL3::SDL3 AND TARGET SDL3-static)
        add_library(SDL3::SDL3 ALIAS SDL3-static)
    endif()
    # OpenXR (ADR-2421): the preview tarball bundles the Khronos OpenXR headers (Apache-2.0 OR
    # MIT) it builds its GPU XR support against; the RHI and gamut_xr compile against that same
    # copy, without prototypes (functions come from SDL's dynamically loaded loader).
    if(GAMUT_SDL_PREVIEW AND EXISTS "${sdl3_SOURCE_DIR}/src/video/khronos/openxr/openxr.h" AND NOT TARGET gamut_openxr_headers)
        add_library(gamut_openxr_headers INTERFACE)
        target_include_directories(gamut_openxr_headers SYSTEM INTERFACE "${sdl3_SOURCE_DIR}/src/video/khronos")
        target_compile_definitions(gamut_openxr_headers INTERFACE XR_NO_PROTOTYPES GAMUT_HAS_OPENXR=1)
    endif()
endfunction()

# Luau 0.747 (MIT). https://github.com/luau-lang/luau/releases/tag/0.747
# Only the VM and compiler are linked; the CLI, analysis, code generation and tests are not built.
function(gamut_fetch_luau)
    if(TARGET Luau.VM)
        return()
    endif()
    set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
    set(LUAU_WERROR OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(luau
        URL https://github.com/luau-lang/luau/archive/refs/tags/0.747.tar.gz
        URL_HASH SHA256=2c72471f91c42af7f2c07cc4cc602b27c215346d491d7ab3d80da63050ad43f2
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(luau)
    # Upstream 0.747 reads the DebugLuauUserDefinedClasses flag in BytecodeBuilder.cpp but the flag is
    # defined in Luau.Ast (Parser.cpp), and Luau.Bytecode only links Luau.Common. Single-pass linkers then
    # fail for executables that pull the bytecode builder in before the parser; declare the real edge.
    if(TARGET Luau.Bytecode AND TARGET Luau.Ast)
        target_link_libraries(Luau.Bytecode PUBLIC Luau.Ast)
    endif()
    # Luau's sources are third-party: never apply Gamut warnings-as-errors or sanitizer-only flags.
    foreach(t Luau.VM Luau.Compiler Luau.Ast Luau.Common Luau.Bytecode)
        if(TARGET ${t})
            set_target_properties(${t} PROPERTIES POSITION_INDEPENDENT_CODE ON)
            # Upstream builds warning-free with its own flags; GCC -O3 reports false-positive
            # -Warray-bounds in lgc.cpp. Silence third-party diagnostics rather than patch them.
            get_target_property(_type ${t} TYPE)
            if(NOT _type STREQUAL "INTERFACE_LIBRARY")
                target_compile_options(${t} PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
            endif()
        endif()
    endforeach()
endfunction()

# Jolt Physics 5.7.0 (MIT). https://github.com/jrouwe/JoltPhysics/releases/tag/v5.7.0
# Built as a static library without samples, tests, debug renderer, profiler or GPU compute.
# AVX/AVX2/FMA/F16C/LZCNT/TZCNT are disabled so binaries run on every x86-64 CPU with SSE4.2;
# ARM builds use NEON automatically.
# ThreadSanitizer only understands synchronization it can see: third-party libraries that run on
# Gamut worker threads (Jolt's job graph, Box2D tasks, miniaudio's mixer) must be instrumented
# too, or their atomics look like data races. Only TSan is propagated; warnings stay disabled.
function(gamut_third_party_tsan target)
    if(GAMUT_SANITIZE MATCHES "thread" AND NOT MSVC)
        target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target} INTERFACE -fsanitize=thread)
    endif()
endfunction()

function(gamut_fetch_jolt)
    if(TARGET Jolt)
        return()
    endif()
    foreach(opt TARGET_UNIT_TESTS TARGET_HELLO_WORLD TARGET_PERFORMANCE_TEST TARGET_SAMPLES TARGET_VIEWER
                ENABLE_ALL_WARNINGS INTERPROCEDURAL_OPTIMIZATION FLOATING_POINT_EXCEPTIONS_ENABLED ENABLE_INSTALL
                OVERRIDE_CXX_FLAGS JPH_USE_DX12 JPH_USE_VK JPH_USE_MTL JPH_USE_CPU_COMPUTE USE_AVX USE_AVX2 USE_AVX512
                USE_F16C USE_FMADD USE_LZCNT USE_TZCNT DEBUG_RENDERER_IN_DEBUG_AND_RELEASE PROFILER_IN_DEBUG_AND_RELEASE
                ENABLE_OBJECT_STREAM USE_STATIC_MSVC_RUNTIME_LIBRARY GENERATE_DEBUG_SYMBOLS JPH_BUILD_SHARED_LIBS)
        set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    # Gamut subclasses Jolt interfaces (job system, listeners) from RTTI-enabled code.
    set(CPP_RTTI_ENABLED ON CACHE BOOL "" FORCE)
    set(OBJECT_LAYER_BITS 32 CACHE STRING "" FORCE)
    FetchContent_Declare(JoltPhysics
        URL https://github.com/jrouwe/JoltPhysics/archive/refs/tags/v5.7.0.tar.gz
        URL_HASH SHA256=9a0a405f2375dc4bd9f72486c56e1cbc7794c6a62e42fc48fadea45dfc93dacc
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR Build
        EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(JoltPhysics)
    set_target_properties(Jolt PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(Jolt PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(Jolt)
endfunction()

# Box2D 3.2.0 (MIT). https://github.com/erincatto/box2d/releases/tag/v3.2.0
function(gamut_fetch_box2d)
    if(TARGET box2d)
        return()
    endif()
    foreach(opt BOX2D_SAMPLES BOX2D_BENCHMARKS BOX2D_DOCS BOX2D_UNIT_TESTS BOX2D_VALIDATE BOX2D_PROFILE
                BOX2D_SANITIZE BOX2D_COMPILE_WARNING_AS_ERROR BOX2D_DOUBLE_PRECISION)
        set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    FetchContent_Declare(box2d
        URL https://github.com/erincatto/box2d/archive/refs/tags/v3.2.0.tar.gz
        URL_HASH SHA256=ffec747b27a2267016f8d0240d658c82d187fb2271fa0f69fcbe53fbc067180d
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(box2d)
    set_target_properties(box2d PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(box2d PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(box2d)
endfunction()

# stb_vorbis v1.22 (the latest release, shipped in miniaudio's extras) frees uninitialised
# pointers and overflows allocation sizes on a malformed comment header, and leaks temporary
# codebook buffers when setup fails on a malformed codebook: both found by the
# `fuzz: audio clip decoding` robustness target (the leak under LeakSanitizer). Gamut compiles a copy patched at configure time;
# configuration fails if an anchor no longer matches, so a miniaudio update cannot silently drop
# the fix. Output: ${out_dir}/gamut_stb_vorbis.c.
# Replaces `from` with `to` in the variable `text_var`; fails configuration when `from` is absent.
function(gamut_patch_text text_var file from to)
    string(FIND "${${text_var}}" "${from}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "Gamut patch: anchor not found in ${file}; review the patch in cmake/GamutDependencies.cmake")
    endif()
    string(REPLACE "${from}" "${to}" patched "${${text_var}}")
    set(${text_var} "${patched}" PARENT_SCOPE)
endfunction()

function(gamut_patch_stb_vorbis src out_dir)
    file(READ ${src} text)
    gamut_patch_text(text ${src}
        [=[   len = get32_packet(f);
   f->vendor = (char*)setup_malloc(f, sizeof(char) * (len+1));]=]
        [=[   len = get32_packet(f);
   if (len < 0 || len > (1 << 24))                  return error(f, VORBIS_invalid_setup); /* Gamut patch */
   f->vendor = (char*)setup_malloc(f, sizeof(char) * (len+1));]=])
    gamut_patch_text(text ${src}
        [=[   f->comment_list_length = get32_packet(f);
   f->comment_list = NULL;
   if (f->comment_list_length > 0)
   {
      f->comment_list = (char**) setup_malloc(f, sizeof(char*) * (f->comment_list_length));
      if (f->comment_list == NULL)                  return error(f, VORBIS_outofmem);
   }]=]
        [=[   f->comment_list_length = get32_packet(f);
   f->comment_list = NULL;
   if (f->comment_list_length < 0 || f->comment_list_length > (1 << 16)) { /* Gamut patch */
      f->comment_list_length = 0;
      return error(f, VORBIS_invalid_setup);
   }
   if (f->comment_list_length > 0)
   {
      f->comment_list = (char**) setup_malloc(f, sizeof(char*) * (f->comment_list_length));
      if (f->comment_list == NULL) { f->comment_list_length = 0; return error(f, VORBIS_outofmem); }
      memset(f->comment_list, 0, sizeof(char*) * f->comment_list_length); /* Gamut patch */
   }]=])
    gamut_patch_text(text ${src}
        [=[      len = get32_packet(f);
      f->comment_list[i] = (char*)setup_malloc(f, sizeof(char) * (len+1));]=]
        [=[      len = get32_packet(f);
      if (len < 0 || len > (1 << 24))               return error(f, VORBIS_invalid_setup); /* Gamut patch */
      f->comment_list[i] = (char*)setup_malloc(f, sizeof(char) * (len+1));]=])
    gamut_patch_text(text ${src}
        [=[   int setup_offset;
   int temp_offset;
]=]
        [=[   int setup_offset;
   int temp_offset;
   void *gamut_temp[8]; /* Gamut patch: heap temp blocks still owned if setup fails */
]=])
    gamut_patch_text(text ${src}
        [=[   return malloc(sz);
}

static void setup_temp_free(vorb *f, void *p, int sz)
{
   if (f->alloc.alloc_buffer) {
      f->temp_offset += (sz+7)&~7;
      return;
   }
   free(p);
}]=]
        [=[   { /* Gamut patch: remember heap temp blocks so an early error return cannot leak them */
      void *p = malloc(sz);
      int i;
      for (i=0; p && i < 8; ++i) if (!f->gamut_temp[i]) { f->gamut_temp[i] = p; break; }
      return p;
   }
}

static void setup_temp_free(vorb *f, void *p, int sz)
{
   int i;
   if (f->alloc.alloc_buffer) {
      f->temp_offset += (sz+7)&~7;
      return;
   }
   for (i=0; p && i < 8; ++i) if (f->gamut_temp[i] == p) { f->gamut_temp[i] = NULL; break; }
   free(p);
}]=])
    gamut_patch_text(text ${src}
        [=[   setup_free(p, p->vendor);
]=]
        [=[   for (i=0; i < 8; ++i) { /* Gamut patch: free leftover temp blocks a codebook does not own */
      int k, owned = 0;
      if (!p->gamut_temp[i]) continue;
      for (k=0; p->codebooks && k < p->codebook_count; ++k)
         if (p->codebooks[k].codewords == p->gamut_temp[i]) owned = 1;
      if (!owned) free(p->gamut_temp[i]);
      p->gamut_temp[i] = NULL;
   }
   setup_free(p, p->vendor);
]=])
    file(WRITE ${out_dir}/gamut_stb_vorbis.c.tmp "${text}")
    # Only touch the output when it changes, so reconfiguring does not rebuild miniaudio.
    file(COPY_FILE ${out_dir}/gamut_stb_vorbis.c.tmp ${out_dir}/gamut_stb_vorbis.c ONLY_IF_DIFFERENT)
    file(REMOVE ${out_dir}/gamut_stb_vorbis.c.tmp)
endfunction()

# miniaudio 0.11.26 (public domain / MIT-0). Single-file library: Gamut compiles the
# implementation in its own translation unit (engine/audio/third_party/miniaudio_impl.c) with
# third-party warning settings; stb_vorbis from miniaudio's extras provides Ogg Vorbis.
function(gamut_fetch_miniaudio)
    if(TARGET gamut_miniaudio)
        return()
    endif()
    FetchContent_Declare(miniaudio
        URL https://github.com/mackron/miniaudio/archive/refs/tags/0.11.26.tar.gz
        URL_HASH SHA256=838ba55a21c9142adf7b76bdc4351e5cd8b7ae128f46b25ec25f94ae9969c600
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake) # use the sources only, not miniaudio's CMake project
    FetchContent_MakeAvailable(miniaudio)
    set(GAMUT_MINIAUDIO_DIR ${miniaudio_SOURCE_DIR} CACHE INTERNAL "miniaudio source directory")
    set(patched ${CMAKE_BINARY_DIR}/gamut_patched/miniaudio)
    gamut_patch_stb_vorbis(${miniaudio_SOURCE_DIR}/extras/stb_vorbis.c ${patched})
    add_library(gamut_miniaudio STATIC ${PROJECT_SOURCE_DIR}/engine/audio/third_party/miniaudio_impl.c)
    target_include_directories(gamut_miniaudio SYSTEM PUBLIC ${miniaudio_SOURCE_DIR})
    target_include_directories(gamut_miniaudio PRIVATE ${patched})
    target_compile_definitions(gamut_miniaudio PUBLIC MA_NO_ENCODING)
    set_target_properties(gamut_miniaudio PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 99)
    target_compile_options(gamut_miniaudio PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_miniaudio)
    if(IOS)
        # ADR-2617: on iOS miniaudio sets up the AVAudioSession, which is Objective-C
        # (enable_language(OBJC) is in the top-level CMakeLists.txt).
        set_source_files_properties(${PROJECT_SOURCE_DIR}/engine/audio/third_party/miniaudio_impl.c PROPERTIES LANGUAGE OBJC)
        target_compile_definitions(gamut_miniaudio PUBLIC MA_NO_RUNTIME_LINKING)
        target_link_libraries(gamut_miniaudio PUBLIC "-framework Foundation" "-framework AVFoundation" "-framework CoreFoundation"
            "-framework CoreAudio" "-framework AudioToolbox")
    elseif(APPLE)
        target_compile_definitions(gamut_miniaudio PUBLIC MA_NO_RUNTIME_LINKING)
        target_link_libraries(gamut_miniaudio PUBLIC "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox")
    elseif(UNIX)
        find_package(Threads REQUIRED)
        target_link_libraries(gamut_miniaudio PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)
    endif()
endfunction()

# Recast & Detour 1.6.0 (zlib). https://github.com/recastnavigation/recastnavigation/releases/tag/v1.6.0
# Gamut compiles Recast (navmesh generation), Detour (navmesh + queries) and DetourCrowd (agent
# steering/avoidance) sources into one static library instead of using the upstream CMake project
# (which adds install/export rules and demo targets).
function(gamut_fetch_recast)
    if(TARGET gamut_recast)
        return()
    endif()
    FetchContent_Declare(recastnavigation
        URL https://github.com/recastnavigation/recastnavigation/archive/refs/tags/v1.6.0.tar.gz
        URL_HASH SHA256=d48ca0121962fa0639502c0f56c4e3ae72f98e55d88727225444f500775c0074
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(recastnavigation)
    set(dir ${recastnavigation_SOURCE_DIR})
    file(GLOB sources ${dir}/Recast/Source/*.cpp ${dir}/Detour/Source/*.cpp ${dir}/DetourCrowd/Source/*.cpp)
    add_library(gamut_recast STATIC ${sources})
    target_include_directories(gamut_recast SYSTEM PUBLIC ${dir}/Recast/Include ${dir}/Detour/Include ${dir}/DetourCrowd/Include)
    set_target_properties(gamut_recast PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(gamut_recast PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_recast)
endfunction()

# ENet 1.3.18 (MIT). https://github.com/lsalzman/enet/releases/tag/v1.3.18
# Reliable/unreliable UDP transport used by engine/net. Compiled from source into a static library
# with the POSIX feature macros its configure step would detect (all present on Linux/macOS).
function(gamut_fetch_enet)
    if(TARGET gamut_enet)
        return()
    endif()
    FetchContent_Declare(enet
        URL https://github.com/lsalzman/enet/archive/refs/tags/v1.3.18.tar.gz
        URL_HASH SHA256=28603c895f9ed24a846478180ee72c7376b39b4bb1287b73877e5eae7d96b0dd
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(enet)
    set(dir ${enet_SOURCE_DIR})
    add_library(gamut_enet STATIC
        ${dir}/callbacks.c ${dir}/compress.c ${dir}/host.c ${dir}/list.c ${dir}/packet.c
        ${dir}/peer.c ${dir}/protocol.c ${dir}/unix.c ${dir}/win32.c)
    target_include_directories(gamut_enet SYSTEM PUBLIC ${dir}/include)
    set_target_properties(gamut_enet PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 99)
    target_compile_options(gamut_enet PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    if(WIN32)
        target_compile_definitions(gamut_enet PRIVATE _WINSOCK_DEPRECATED_NO_WARNINGS _CRT_SECURE_NO_WARNINGS)
        target_link_libraries(gamut_enet PUBLIC ws2_32 winmm)
    elseif(UNIX)
        target_compile_definitions(gamut_enet PRIVATE HAS_FCNTL=1 HAS_POLL=1 HAS_GETADDRINFO=1 HAS_GETNAMEINFO=1
            HAS_INET_PTON=1 HAS_INET_NTOP=1 HAS_MSGHDR_FLAGS=1 HAS_SOCKLEN_T=1)
    endif()
    gamut_third_party_tsan(gamut_enet)
endfunction()

# Monocypher 4.0.3 (CC0-1.0 or BSD-2-Clause). https://monocypher.org/
# X25519, BLAKE2b and XChaCha20-Poly1305 for encrypted, authenticated multiplayer sessions
# (engine/net/src/secure.cpp, ADR-0028); BLAKE2b and Ed25519 for `.vpak` integrity and
# signatures (ADR-0154). Compiled into a static library.
function(gamut_fetch_monocypher)
    if(TARGET gamut_monocypher)
        return()
    endif()
    FetchContent_Declare(monocypher
        URL https://github.com/LoupVaillant/Monocypher/archive/refs/tags/4.0.3.tar.gz
        URL_HASH SHA256=a7cbae546fbdc489bca632c3747e1ceb8ca3d4bd39e2706a0916f28ccd280e50
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(monocypher)
    # The optional Ed25519 (SHA-512) file signs `.vpak` archives with standard RFC 8032
    # signatures (engine/core pack.cpp, ADR-0154).
    add_library(gamut_monocypher STATIC ${monocypher_SOURCE_DIR}/src/monocypher.c
                                         ${monocypher_SOURCE_DIR}/src/optional/monocypher-ed25519.c)
    target_include_directories(gamut_monocypher SYSTEM PUBLIC ${monocypher_SOURCE_DIR}/src
                                                               ${monocypher_SOURCE_DIR}/src/optional)
    set_target_properties(gamut_monocypher PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 99)
    target_compile_options(gamut_monocypher PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_monocypher)
endfunction()

# noise-c (MIT), commit cfe25410 (2023-12-07). https://github.com/rweather/noise-c
# The reference C implementation of the Noise Protocol Framework (rev 34). Multiplayer sessions
# use its Noise_NX_25519_ChaChaPoly_BLAKE2b handshake and CipherStates instead of a handshake of
# our own (engine/net/src/secure.cpp, ADR-0467). Built from its portable reference backends;
# randomness comes from Gamut's OS generator (engine/net/src/noise_rand.cpp) instead of
# rand_os.c. Curve448, NewHope and AES-GCM are compiled only because the name tables reference
# them; Gamut never selects them.
function(gamut_fetch_noise_c)
    if(TARGET gamut_noise_c)
        return()
    endif()
    FetchContent_Declare(noise_c
        URL https://github.com/rweather/noise-c/archive/cfe25410979a87391bb9ac8d4d4bef64e9f268c6.tar.gz
        URL_HASH SHA256=d95cdd666124e9d1175c0c24024d7cabcd71149a9dbfe0de3aca43c562f7ac12
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(noise_c)
    set(d ${noise_c_SOURCE_DIR}/src)
    add_library(gamut_noise_c STATIC
        ${d}/protocol/cipherstate.c ${d}/protocol/dhstate.c ${d}/protocol/errors.c
        ${d}/protocol/handshakestate.c ${d}/protocol/hashstate.c ${d}/protocol/internal.c
        ${d}/protocol/names.c ${d}/protocol/patterns.c ${d}/protocol/randstate.c
        ${d}/protocol/signstate.c ${d}/protocol/symmetricstate.c ${d}/protocol/util.c
        ${d}/backend/ref/cipher-aesgcm.c ${d}/backend/ref/cipher-chachapoly.c
        ${d}/backend/ref/dh-curve25519.c
        ${d}/backend/ref/hash-blake2b.c ${d}/backend/ref/hash-blake2s.c ${d}/backend/ref/hash-sha256.c
        ${d}/backend/ref/hash-sha512.c ${d}/backend/ref/sign-ed25519.c
        ${d}/crypto/aes/rijndael-alg-fst.c ${d}/crypto/blake2/blake2b.c ${d}/crypto/blake2/blake2s.c
        ${d}/crypto/chacha/chacha.c ${d}/crypto/donna/poly1305-donna.c ${d}/crypto/ghash/ghash.c
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/noise_c/unused_dh.c # Curve448 and NewHope left out (MSVC)
        ${d}/crypto/sha2/sha256.c ${d}/crypto/sha2/sha512.c ${d}/crypto/ed25519/ed25519.c)
    target_include_directories(gamut_noise_c SYSTEM PUBLIC ${noise_c_SOURCE_DIR}/include)
    target_include_directories(gamut_noise_c PRIVATE ${d} ${d}/protocol)
    target_compile_definitions(gamut_noise_c PRIVATE ED25519_CUSTOMHASH ED25519_CUSTOMRANDOM)
    set_target_properties(gamut_noise_c PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 99)
    target_compile_options(gamut_noise_c PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_noise_c)
endfunction()

# libdeflate 1.27 (MIT). https://github.com/ebiggers/libdeflate/releases/tag/v1.27
# gzip decoding of the vendored MakeHuman targets and base mesh for the MIMIC human generator
# (engine/human, ADR-0423). Only the decompressor is built.
function(gamut_fetch_libdeflate)
    if(TARGET gamut_libdeflate)
        return()
    endif()
    FetchContent_Declare(libdeflate
        URL https://github.com/ebiggers/libdeflate/archive/refs/tags/v1.27.tar.gz
        URL_HASH SHA256=ba2050017be82bac2b18b0bb0e27f1991fc2365cbe5ad5582e05371c617ab1cb
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(libdeflate)
    set(_ld ${libdeflate_SOURCE_DIR}/lib)
    add_library(gamut_libdeflate STATIC ${_ld}/deflate_decompress.c ${_ld}/gzip_decompress.c ${_ld}/crc32.c
                                         ${_ld}/utils.c ${_ld}/x86/cpu_features.c ${_ld}/arm/cpu_features.c)
    target_include_directories(gamut_libdeflate SYSTEM PUBLIC ${libdeflate_SOURCE_DIR})
    target_compile_definitions(gamut_libdeflate PRIVATE LIBDEFLATE_STATIC)
    target_compile_definitions(gamut_libdeflate INTERFACE LIBDEFLATE_STATIC)
    set_target_properties(gamut_libdeflate PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 11) # as upstream: lib_common.h needs C11 atomics or __STDC_NO_ATOMICS__
    target_compile_options(gamut_libdeflate PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_libdeflate)
endfunction()

# glslang 16.6.0 (BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0; see its LICENSE.txt).
# https://github.com/KhronosGroup/glslang/releases/tag/16.6.0
# GLSL -> SPIR-V for project surface shaders compiled at run time (engine/shadercompiler,
# ADR-0035). Only the GLSL front end and SPIR-V back end are built (no HLSL, optimizer or tools).
function(gamut_fetch_glslang)
    if(TARGET glslang)
        return()
    endif()
    foreach(opt ENABLE_GLSLANG_BINARIES ENABLE_HLSL ENABLE_OPT GLSLANG_TESTS GLSLANG_ENABLE_INSTALL BUILD_EXTERNAL
                ENABLE_PCH ENABLE_GLSLANG_JS BUILD_WERROR)
        set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    # RTTI on: the engine is built with RTTI and UBSan's vptr check needs glslang's type info.
    set(ENABLE_RTTI ON CACHE BOOL "" FORCE)
    FetchContent_Declare(glslang
        URL https://github.com/KhronosGroup/glslang/archive/refs/tags/16.6.0.tar.gz
        URL_HASH SHA256=9c09b901149c729df745057dafa815278aaa101b84d2b6e14f16a42de52f97f2
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(glslang)
    # The generated Bison parser (glslang_tab.cpp) is mostly one huge parse function: at -O3
    # it took 53 s, the second-slowest third-party file, and at -O1 it takes 11 s. Run-time
    # cost is nil: compiling every built-in shader (shader_compiler_tests, cache off) took
    # 0.57 s either way. GCC and Clang only. SPIRV-Cross was measured too and gains only ~28%.
    if(NOT MSVC)
        set_source_files_properties(${glslang_SOURCE_DIR}/glslang/MachineIndependent/glslang_tab.cpp
            TARGET_DIRECTORY glslang
            PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-O1>")
    endif()
    foreach(t glslang SPIRV glslang-default-resource-limits GenericCodeGen MachineIndependent OSDependent)
        if(TARGET ${t})
            get_target_property(_type ${t} TYPE)
            if(NOT _type STREQUAL "INTERFACE_LIBRARY" AND NOT _type STREQUAL "ALIAS")
                set_target_properties(${t} PROPERTIES POSITION_INDEPENDENT_CODE ON)
                target_compile_options(${t} PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
                gamut_third_party_tsan(${t})
            endif()
        endif()
    endforeach()
endfunction()

# SPIRV-Cross vulkan-sdk-1.4.363.0 (Apache-2.0).
# https://github.com/KhronosGroup/SPIRV-Cross/releases/tag/vulkan-sdk-1.4.363.0
# SPIR-V -> MSL for surface shaders on Metal, and resource reflection. Core, GLSL and MSL only.
function(gamut_fetch_spirv_cross)
    if(TARGET spirv-cross-msl)
        return()
    endif()
    foreach(opt SPIRV_CROSS_CLI SPIRV_CROSS_ENABLE_TESTS SPIRV_CROSS_ENABLE_HLSL SPIRV_CROSS_ENABLE_CPP
                SPIRV_CROSS_ENABLE_REFLECT SPIRV_CROSS_ENABLE_C_API SPIRV_CROSS_ENABLE_UTIL SPIRV_CROSS_SHARED)
        set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_FORCE_PIC ON CACHE BOOL "" FORCE)
    FetchContent_Declare(spirv_cross
        URL https://github.com/KhronosGroup/SPIRV-Cross/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz
        URL_HASH SHA256=f708982e88b763ef5b0394ed468fc2c3628f68cdab89f2e7a946cd628c04e721
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(spirv_cross)
    foreach(t spirv-cross-core spirv-cross-glsl spirv-cross-msl)
        target_compile_options(${t} PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
        gamut_third_party_tsan(${t})
    endforeach()
endfunction()

# bc7enc_rdo, commit b9438627eef73a1157e84201b6fa6eb2ffd6d9f0 (MIT, alternatively public domain
# (Unlicense)). https://github.com/richgel999/bc7enc_rdo
# BC1/BC3 (rgbcx) and BC7 (bc7enc) block encoders plus the BC7 decoder for the texture cooker
# (engine/assets texture_compression.cpp, ADR-0047). No releases exist, so a commit is pinned.
function(gamut_fetch_bc7enc)
    if(TARGET gamut_bc7enc)
        return()
    endif()
    FetchContent_Declare(bc7enc_rdo
        URL https://github.com/richgel999/bc7enc_rdo/archive/b9438627eef73a1157e84201b6fa6eb2ffd6d9f0.tar.gz
        URL_HASH SHA256=bbb33d1dbb6178a3a2c044956c3cc0b8ea9fc2f2903824379dd86f87d53b64c6
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(bc7enc_rdo)
    add_library(gamut_bc7enc STATIC
        ${bc7enc_rdo_SOURCE_DIR}/rgbcx.cpp
        ${bc7enc_rdo_SOURCE_DIR}/bc7enc.cpp
        ${bc7enc_rdo_SOURCE_DIR}/bc7decomp.cpp)
    target_include_directories(gamut_bc7enc SYSTEM PUBLIC ${bc7enc_rdo_SOURCE_DIR})
    set_target_properties(gamut_bc7enc PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(gamut_bc7enc PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_bc7enc)
endfunction()

# Arm ASTC Encoder 5.7.1 (Apache-2.0). https://github.com/ARM-software/astc-encoder/releases/tag/5.7.1
# ASTC LDR block encoder/decoder for the texture cooker's mobile variants (ADR-0047). Only the
# codec library sources (Source/astcenc_*.cpp) are built; the SIMD path follows the compiler's
# baseline ISA (SSE2 on x86-64, NEON on arm64).
function(gamut_fetch_astcenc)
    if(TARGET gamut_astcenc)
        return()
    endif()
    FetchContent_Declare(astcenc
        URL https://github.com/ARM-software/astc-encoder/archive/refs/tags/5.7.1.tar.gz
        URL_HASH SHA256=37ff3928c4c156fb3ac0d1adb5df144ff9c5cdbc8a8e1ffeb20229cc7f35c767
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(astcenc)
    file(GLOB _astc_sources ${astcenc_SOURCE_DIR}/Source/astcenc_*.cpp)
    add_library(gamut_astcenc STATIC ${_astc_sources})
    target_include_directories(gamut_astcenc SYSTEM PUBLIC ${astcenc_SOURCE_DIR}/Source)
    set_target_properties(gamut_astcenc PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(gamut_astcenc PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_astcenc)
endfunction()

# meshoptimizer 1.3 (MIT). https://github.com/zeux/meshoptimizer/releases/tag/v1.3
# Vertex cache / overdraw / vertex fetch optimisation and LOD simplification for meshes
# (engine/render mesh_optimize.cpp, ADR-0049). The library sources are built directly.
function(gamut_fetch_meshoptimizer)
    if(TARGET gamut_meshoptimizer)
        return()
    endif()
    FetchContent_Declare(meshoptimizer
        URL https://github.com/zeux/meshoptimizer/archive/refs/tags/v1.3.tar.gz
        URL_HASH SHA256=ca4f47d451201593904b9e3067fa54b65db94bc34ab5173864950862b748a145
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(meshoptimizer)
    file(GLOB _meshopt_sources ${meshoptimizer_SOURCE_DIR}/src/*.cpp)
    add_library(gamut_meshoptimizer STATIC ${_meshopt_sources})
    target_include_directories(gamut_meshoptimizer SYSTEM PUBLIC ${meshoptimizer_SOURCE_DIR}/src)
    set_target_properties(gamut_meshoptimizer PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(gamut_meshoptimizer PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_meshoptimizer)
endfunction()

# Draco 1.5.9 (Apache-2.0). https://github.com/google/draco
# Decoder only, for KHR_draco_mesh_compression in glTF import (engine/assets importers.cpp,
# ADR-0801). Draco's own CMake builds encoders, tools and IO; the decoder sources are compiled
# directly with a fixed feature header (mesh + point cloud decoding, both edgebreaker variants,
# backwards compatibility for older bitstreams).
function(gamut_fetch_draco)
    if(TARGET gamut_draco)
        return()
    endif()
    FetchContent_Declare(draco
        URL https://github.com/google/draco/archive/refs/tags/1.5.9.tar.gz
        URL_HASH SHA256=5b84e0e212ccc7b03ace681760a65a66fe2481a5f54df65154cfc8f0cbb87148
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(draco)
    set(_d ${draco_SOURCE_DIR}/src/draco)
    file(GLOB _draco_sources
        ${_d}/attributes/*.cc
        ${_d}/compression/attributes/*decoder*.cc
        ${_d}/compression/bit_coders/*decoder.cc
        ${_d}/compression/decode.cc
        ${_d}/compression/draco_compression_options.cc
        ${_d}/compression/entropy/shannon_entropy.cc
        ${_d}/compression/entropy/symbol_decoding.cc
        ${_d}/compression/mesh/mesh_decoder.cc
        ${_d}/compression/mesh/mesh_edgebreaker_decoder.cc
        ${_d}/compression/mesh/mesh_edgebreaker_decoder_impl.cc
        ${_d}/compression/mesh/mesh_sequential_decoder.cc
        ${_d}/compression/point_cloud/algorithms/*decoder.cc
        ${_d}/compression/point_cloud/point_cloud_decoder.cc
        ${_d}/compression/point_cloud/point_cloud_kd_tree_decoder.cc
        ${_d}/compression/point_cloud/point_cloud_sequential_decoder.cc
        ${_d}/core/*.cc
        ${_d}/mesh/*.cc
        ${_d}/metadata/*.cc
        ${_d}/point_cloud/*.cc)
    list(FILTER _draco_sources EXCLUDE REGEX "(_test|test_utils|_encoder|_encode)\\.cc$")
    set(_feat ${CMAKE_CURRENT_BINARY_DIR}/gamut_draco/draco/draco_features.h)
    file(WRITE ${_feat}.new "#ifndef DRACO_FEATURES_H_\n#define DRACO_FEATURES_H_\n"
        "#define DRACO_MESH_COMPRESSION_SUPPORTED\n#define DRACO_NORMAL_ENCODING_SUPPORTED\n"
        "#define DRACO_STANDARD_EDGEBREAKER_SUPPORTED\n#define DRACO_PREDICTIVE_EDGEBREAKER_SUPPORTED\n"
        "#define DRACO_POINT_CLOUD_COMPRESSION_SUPPORTED\n#define DRACO_BACKWARDS_COMPATIBILITY_SUPPORTED\n#endif\n")
    file(COPY_FILE ${_feat}.new ${_feat} ONLY_IF_DIFFERENT)
    add_library(gamut_draco STATIC ${_draco_sources})
    target_include_directories(gamut_draco SYSTEM PUBLIC ${draco_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR}/gamut_draco)
    target_compile_features(gamut_draco PUBLIC cxx_std_17)
    set_target_properties(gamut_draco PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(gamut_draco PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_draco)
    if(GAMUT_BUILD_TESTS)
        # Test-only encoder: the asset tests build their Draco fixtures with Draco itself, so no
        # third-party sample files are needed. Never linked into the engine, Studio or games.
        file(GLOB_RECURSE _draco_enc_sources ${_d}/compression/*encod*.cc)
        list(APPEND _draco_enc_sources ${_d}/metadata/metadata_encoder.cc)
        list(FILTER _draco_enc_sources EXCLUDE REGEX "(_test\\.cc|/pmc/)")
        add_library(gamut_draco_encoder STATIC EXCLUDE_FROM_ALL ${_draco_enc_sources})
        target_link_libraries(gamut_draco_encoder PUBLIC gamut_draco)
        target_compile_options(gamut_draco_encoder PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    endif()
endfunction()

# libwebp 1.6.0 (BSD-3-Clause). https://github.com/webmproject/libwebp
# Decoder only (the libwebpdecoder sources: src/dec, the decoding DSP and utils), for WebP
# textures: render::decode_image and glTF EXT_texture_webp (ADR-0802). libwebp's own CMake builds
# the encoder, tools and examples; the sources are compiled directly. SIMD is the baseline the
# compiler targets (SSE2 on x86-64, NEON on arm64); no threads.
function(gamut_fetch_libwebp)
    if(TARGET gamut_webp)
        return()
    endif()
    FetchContent_Declare(libwebp
        URL https://github.com/webmproject/libwebp/archive/refs/tags/v1.6.0.tar.gz
        URL_HASH SHA256=93a852c2b3efafee3723efd4636de855b46f9fe1efddd607e1f42f60fc8f2136
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(libwebp)
    set(_w ${libwebp_SOURCE_DIR}/src)
    file(GLOB _webp_sources ${_w}/dec/*.c ${_w}/dsp/*.c ${_w}/utils/*.c)
    list(FILTER _webp_sources EXCLUDE REGEX "/dsp/(enc|cost|ssim|lossless_enc)[^/]*\\.c$")
    list(FILTER _webp_sources EXCLUDE REGEX "/utils/(bit_writer_utils|huffman_encode_utils|quant_levels_utils)\\.c$")
    add_library(gamut_webp STATIC ${_webp_sources})
    target_include_directories(gamut_webp SYSTEM PUBLIC ${_w} PRIVATE ${libwebp_SOURCE_DIR})
    set_target_properties(gamut_webp PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 11)
    target_compile_options(gamut_webp PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_webp)
    if(GAMUT_BUILD_TESTS)
        # Test-only encoder: the tests make their WebP fixtures with libwebp itself. Never linked
        # into the engine, Studio or games.
        file(GLOB _webp_enc_sources ${_w}/enc/*.c ${_w}/dsp/enc*.c ${_w}/dsp/cost*.c ${_w}/dsp/ssim*.c
            ${_w}/dsp/lossless_enc*.c ${_w}/utils/bit_writer_utils.c ${_w}/utils/huffman_encode_utils.c
            ${_w}/utils/quant_levels_utils.c ${libwebp_SOURCE_DIR}/sharpyuv/*.c)
        add_library(gamut_webp_encoder STATIC EXCLUDE_FROM_ALL ${_webp_enc_sources})
        target_include_directories(gamut_webp_encoder PRIVATE ${libwebp_SOURCE_DIR})
        target_link_libraries(gamut_webp_encoder PUBLIC gamut_webp)
        target_compile_options(gamut_webp_encoder PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    endif()
endfunction()

# Basis Universal v2_50 (Apache-2.0). https://github.com/BinomialLLC/basis_universal
# Transcoder only (transcoder/basisu_transcoder.cpp), for KTX2 textures: render::decode_image and
# glTF KHR_texture_basisu (ADR-0803). ETC1S (BasisLZ), UASTC and XUASTC LDR files are transcoded
# to RGBA8 on the CPU and then cooked like any other texture. Zstd supercompression uses the
# already-pinned zstd (gamut_zstd) through its stable API; transcode targets Gamut never asks for
# (PVRTC1/2, ATC, FXT1) are compiled out. The encoder is not built.
function(gamut_fetch_basisu)
    if(TARGET gamut_basisu)
        return()
    endif()
    FetchContent_Declare(basisu
        URL https://github.com/BinomialLLC/basis_universal/archive/refs/tags/v2_50.tar.gz
        URL_HASH SHA256=216e49e1f4213d4bfa4afaa07527e16bac28533dddd444197d3aa19230ac130c
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(basisu)
    add_library(gamut_basisu STATIC ${basisu_SOURCE_DIR}/transcoder/basisu_transcoder.cpp)
    target_include_directories(gamut_basisu SYSTEM PUBLIC ${basisu_SOURCE_DIR}/transcoder)
    target_compile_definitions(gamut_basisu PUBLIC BASISD_SUPPORT_KTX2=1 BASISD_SUPPORT_KTX2_ZSTD=1
        BASISD_SUPPORT_PVRTC1=0 BASISD_SUPPORT_PVRTC2=0 BASISD_SUPPORT_ATC=0 BASISD_SUPPORT_FXT1=0)
    # Always NDEBUG: the transcoder asserts on some invalid inputs, which must return errors instead.
    target_compile_definitions(gamut_basisu PRIVATE NDEBUG)
    target_compile_features(gamut_basisu PUBLIC cxx_std_17)
    target_link_libraries(gamut_basisu PRIVATE gamut_zstd)
    set_target_properties(gamut_basisu PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # -fno-strict-aliasing, as upstream's CMake builds it: the transcoder type-puns through
    # pointers, and GCC at -O2/-O3 otherwise miscompiles UASTC HDR (texels come out permuted
    # within blocks; caught by tests/assets/ktx2_tests.cpp).
    target_compile_options(gamut_basisu PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w /bigobj,-w -fno-strict-aliasing>)
    gamut_third_party_tsan(gamut_basisu)
endfunction()

# xatlas f700c779 (MIT). https://github.com/jpcy/xatlas
# Lightmap UV unwrapping and chart packing for baked lighting (engine/render lightmap.cpp,
# ADR-0122). Built single-threaded (XA_MULTITHREADED=0) so atlases are deterministic.
function(gamut_fetch_xatlas)
    if(TARGET gamut_xatlas)
        return()
    endif()
    FetchContent_Declare(xatlas
        URL https://github.com/jpcy/xatlas/archive/f700c7790aaa030e794b52ba7791a05c085faf0c.tar.gz
        URL_HASH SHA256=57b56dbedab3bf0a487e4c0ed3cc3fe79210d4a008d59a8326af59196a3487eb
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(xatlas)
    add_library(gamut_xatlas STATIC ${xatlas_SOURCE_DIR}/source/xatlas/xatlas.cpp)
    target_include_directories(gamut_xatlas SYSTEM PUBLIC ${xatlas_SOURCE_DIR}/source/xatlas)
    target_compile_definitions(gamut_xatlas PRIVATE XA_MULTITHREADED=0)
    # xatlas relies on <stdlib.h> arriving transitively (realloc, qsort); newer
    # libc++ (Emscripten) no longer provides it, so include it explicitly.
    if(NOT MSVC)
        target_compile_options(gamut_xatlas PRIVATE -include stdlib.h)
    endif()
    set_target_properties(gamut_xatlas PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(gamut_xatlas PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_xatlas)
endfunction()

# V-HACD 4.1.0 (BSD-3-Clause). https://github.com/kmammou/v-hacd/releases/tag/v4.1.0
# Approximate convex decomposition of collision meshes so dynamic bodies can collide with
# concave shapes (engine/physics convex_decomposition.cpp, ADR-0705). Single header
# `include/VHACD.h`; the implementation is compiled into gamut_physics with
# VHACD_DISABLE_THREADING so decompositions are deterministic and run on the engine's job system.
function(gamut_fetch_vhacd)
    if(TARGET gamut_vhacd)
        return()
    endif()
    FetchContent_Declare(vhacd
        URL https://github.com/kmammou/v-hacd/archive/refs/tags/v4.1.0.tar.gz
        URL_HASH SHA256=9fe895cd10ec995d2171b11bde97aaaa221b418a3aaed0f5d9a068ae057d626b
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(vhacd)
    add_library(gamut_vhacd INTERFACE)
    target_include_directories(gamut_vhacd SYSTEM INTERFACE ${vhacd_SOURCE_DIR}/include)
endfunction()

# Zstandard 1.6.0 (BSD-3-Clause; upstream is dual BSD-3-Clause / GPL-2.0-only, Gamut uses it
# under BSD-3-Clause). https://github.com/facebook/zstd/releases/tag/v1.6.0
# Per-entry compression of `.vpak` archives (engine/core pack.cpp, ADR-0154). Only lib/common,
# lib/compress and lib/decompress are built, single-threaded, without the x86-64 assembly
# Huffman decoder (one portable build for every compiler; ZSTD_DISABLE_ASM).
function(gamut_fetch_zstd)
    if(TARGET gamut_zstd)
        return()
    endif()
    FetchContent_Declare(zstd
        URL https://github.com/facebook/zstd/releases/download/v1.6.0/zstd-1.6.0.tar.gz
        URL_HASH SHA256=2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(zstd)
    file(GLOB _zstd_sources ${zstd_SOURCE_DIR}/lib/common/*.c ${zstd_SOURCE_DIR}/lib/compress/*.c
                            ${zstd_SOURCE_DIR}/lib/decompress/*.c)
    add_library(gamut_zstd STATIC ${_zstd_sources})
    target_include_directories(gamut_zstd SYSTEM PUBLIC ${zstd_SOURCE_DIR}/lib)
    target_compile_definitions(gamut_zstd PRIVATE ZSTD_DISABLE_ASM=1
                                                   XXH_NAMESPACE=GAMUT_ZSTD_)
    set_target_properties(gamut_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 99)
    target_compile_options(gamut_zstd PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
    gamut_third_party_tsan(gamut_zstd)
endfunction()

# HarfBuzz 15.2.0 (Old MIT, see COPYING). https://github.com/harfbuzz/harfbuzz/releases/tag/15.2.0
# OpenType text shaping for game UI text (engine/text, ADR-0224): ligatures, contextual forms,
# Indic conjuncts and reordering, mark positioning, kerning. Only the amalgamated core
# (src/harfbuzz.cc) is built, with HarfBuzz's own OpenType font functions: no FreeType, ICU,
# GLib, CoreText, DirectWrite or subsetter.
function(gamut_fetch_harfbuzz)
    if(TARGET gamut_harfbuzz)
        return()
    endif()
    FetchContent_Declare(harfbuzz
        URL https://github.com/harfbuzz/harfbuzz/releases/download/15.2.0/harfbuzz-15.2.0.tar.xz
        URL_HASH SHA256=e2ec49090744383cdbe7df808c1cedaafba06a97be8dc4211fe546ba585f12cb
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(harfbuzz)
    add_library(gamut_harfbuzz STATIC ${harfbuzz_SOURCE_DIR}/src/harfbuzz.cc)
    target_include_directories(gamut_harfbuzz SYSTEM PUBLIC ${harfbuzz_SOURCE_DIR}/src)
    # No exceptions or RTTI are needed; HarfBuzz builds with either. Single-threaded atomics
    # are not used: shaping runs on job threads with immutable font objects.
    set_target_properties(gamut_harfbuzz PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_STANDARD 17)
    target_compile_options(gamut_harfbuzz PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w /bigobj,-w>)
    # hb_blob_create_from_file maps system fonts instead of reading them whole (ADR-0498);
    # Windows uses its file-mapping path without these.
    if(NOT WIN32)
        target_compile_definitions(gamut_harfbuzz PRIVATE HAVE_MMAP=1 HAVE_SYS_MMAN_H=1 HAVE_UNISTD_H=1)
    endif()
    gamut_third_party_tsan(gamut_harfbuzz)
endfunction()

# SheenBidi 3.0.0 (Apache-2.0). https://github.com/Tehreer/SheenBidi/releases/tag/v3.0.0
# Unicode Bidirectional Algorithm (UAX #9) and script runs (UAX #24) for right-to-left and
# mixed-direction UI text (engine/text, ADR-0224). Built as its single unity source file.
function(gamut_fetch_sheenbidi)
    if(TARGET gamut_sheenbidi)
        return()
    endif()
    FetchContent_Declare(sheenbidi
        URL https://github.com/Tehreer/SheenBidi/archive/refs/tags/v3.0.0.tar.gz
        URL_HASH SHA256=86c56014034739ba39a24c23eb00323b0bf6f737354f665786015fca842af786
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR gamut_no_cmake)
    FetchContent_MakeAvailable(sheenbidi)
    add_library(gamut_sheenbidi STATIC ${sheenbidi_SOURCE_DIR}/Source/SheenBidi.c)
    target_include_directories(gamut_sheenbidi SYSTEM PUBLIC ${sheenbidi_SOURCE_DIR}/Headers)
    target_include_directories(gamut_sheenbidi PRIVATE ${sheenbidi_SOURCE_DIR}/Source)
    target_compile_definitions(gamut_sheenbidi PRIVATE SB_CONFIG_UNITY)
    set_target_properties(gamut_sheenbidi PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 11)
    target_compile_options(gamut_sheenbidi PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w /utf-8,-w>)
    gamut_third_party_tsan(gamut_sheenbidi)
endfunction()
