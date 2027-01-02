// SPDX-License-Identifier: Apache-2.0
// File-local (static) stb_image for the Tiled importer's zlib and raw-deflate decoding (ADR-2689);
// see engine/terrain/src/stb_static.hpp. Everything is `static`, so it does not clash with the
// engine's shared stb implementation in gamut_render. Treated as a system header.
#pragma once
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC system_header
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#include "stb_image.h"
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif
