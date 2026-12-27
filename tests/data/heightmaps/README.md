# Heightmap test fixtures (ADR-1278)

Made for Gamut's tests (Apache-2.0, like the rest of the repository) by `generate.py`, which writes
every file with a reference encoder rather than Gamut's own: TIFF with
[tifffile](https://github.com/cgohlke/tifffile) (plus imagecodecs for LZW), OpenEXR with the
[OpenEXR 3.5](https://openexr.com) Python bindings. `tests/terrain/heightmap_formats_tests.cpp`
decodes them and compares every sample.

| Files | Contents |
| --- | --- |
| `f32_*.exr`, `f16_*.exr` | 17 x 9, `Y` = 10x + 3y + 0.25, float and half, compression none/RLE/ZIPS/ZIP/PIZ/PXR24 |
| `f32_tiled_zip.exr` | the same pattern in 8 x 4 tiles |
| `rgb_piz.exr` | the pattern in `R` (with `G` and `B` zero) |
| `f16_b44.exr` | B44, which the decoder refuses by name |
| `noise*_80x64.exr` + `.f32` | 80 x 64 random heights (PIZ half, PIZ float, PXR24 float) and the values OpenEXR reads back, raw little-endian float |
| `*.tif` | the pattern as float32 (none, LZW + float predictor), float16 (deflate + float predictor), float64 (4-row strips), big-endian uint16 (LZW + horizontal predictor), uint8 (PackBits), planar RGB uint16, int16 in 16 x 16 deflate tiles with a GDAL no-data value (-9999) at (0, 0) |
| `f32_ref.pfm` | the pattern as PFM, bottom row first |
| `tiles/hm_x<c>_y<r>.tif` | a 3 x 2 set of 5 x 4 uint16 tiles sharing edges, joining to a 13 x 7 `10x + 3y` image; `other_x0_y0.tif` is a decoy with a different name |
