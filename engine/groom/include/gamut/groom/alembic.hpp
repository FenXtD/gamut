// SPDX-License-Identifier: Apache-2.0
// Alembic groom import (ADR-1935): reads the curves of an Alembic (Ogawa) file, the format DCC
// groomers (Maya XGen, Houdini, Ornatrix, Yeti) export and Unreal imports grooms from, into a
// Groom whose layers hold guides and the file's render strands bound to them (ADR-2304), ready
// to save as .vgroom and rebind to a head or mesh (ADR-1929). A self-contained reader: no Alembic, Imath or HDF5
// dependency, every offset and size bounds-checked, so a damaged file is an error, never a crash.
//
// Read: ICurves (`P`, `nVertices`, `curveBasisAndType`, `width`) under any Xform hierarchy (first
// sample of each transform: scale, translate, rotate, rotate X/Y/Z and matrix ops, `.inherits`),
// and the Unreal groom attributes in `.arbGeomParams` (Epic's "Alembic for Grooms" schema):
// `groom_guide`, `groom_group_id`, `groom_width` and `groom_color`. Linear curves are taken as
// polylines; cubic B-spline, Catmull-Rom and Bezier curves are evaluated. Only the first time
// sample is read: a groom is its rest shape. HDF5 Alembic files (the pre-2013 container) are
// rejected with a message.
#pragma once
#include "gamut/core/result.hpp"
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <span>
#include <string>

namespace gamut::groom {

struct AlembicImport {
    // File units to metres. DCC grooms are in centimetres (Maya's and Unreal's default), so 0.01.
    float scale{0.01f};
    // Guide segments (points - 1); 0 takes the median guide's control point count - 1, clamped to 4..64.
    std::uint32_t segments{0};
    // Without `groom_guide` curves, one strand in this many (spread evenly over the roots) becomes
    // a guide, at most `max_guides` per layer; the rest are counted as render strands.
    std::uint32_t strands_per_guide{64};
    std::uint32_t max_guides{8000};
    // ADR-2304: keep the file's render strands as authored strands, each bound to its nearest
    // guides, rather than only their count (strands then regrow from the guides on bind).
    bool keep_strands{true};
    // Authored strand segments; 0 takes the median strand's control point count - 1, clamped to 4..128.
    std::uint32_t strand_segments{0};
};

struct AlembicReport {
    std::uint32_t curve_objects{0}; // ICurves objects read
    std::uint32_t curves{0};        // curves read (guides and strands)
    std::uint32_t file_guides{0};   // curves marked groom_guide = 1
    std::uint32_t skipped{0};       // curves with fewer than 2 points or shorter than 0.1 mm
    std::uint32_t transforms{0};    // Xform objects applied
};

// One layer per ICurves object and `groom_group_id` (named after the object, "_<id>" appended
// when it has several groups), region Custom. Guides are the file's guide curves, or strands
// picked from the rest; each is resampled to the segment count. Each layer's style takes the
// median length, the root and tip widths (Alembic widths are diameters) and the root and tip
// colours of its strands, a guide spacing from the guides' roots, and no curl or frizz (the
// shapes come from the guides).
[[nodiscard]] Result<Groom> import_alembic_groom(std::span<const std::uint8_t> bytes, const AlembicImport& options = {},
                                                 AlembicReport* report = nullptr, std::string name = {});

} // namespace gamut::groom
