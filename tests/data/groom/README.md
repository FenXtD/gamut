# Alembic groom fixtures (ADR-1935)

Made for Gamut's tests (Apache-2.0, like the rest of the repository) by `generate.cpp`, which writes
both files with the reference [Alembic](https://github.com/alembic/alembic) 1.8 library (Ogawa)
rather than Gamut's own code. `tests/groom/groom_alembic_tests.cpp` reads them with
`groom::import_alembic_groom` and checks the values below, which Alembic's own reader gives too
(curve 0's root is (0, 150, -10) cm after the transform).

Build it against an Alembic and Imath install:
`g++ -std=c++17 generate.cpp -lAlembic -lImath-3_2 -o generate && ./generate alembic_linear_guides.abc alembic_bspline.abc alembic_animated.abc`

| File | Contents (centimetres) |
| --- | --- |
| `alembic_linear_guides.abc` | Xform `head` (translate (0, 150, 0), rotate 90 degrees about +Y) over ICurves `scalp`: 240 linear curves of 8 points hanging 20 cm straight down from a 10 cm circle; vertex `width` 0.01 at the root to 0.004 at the tip; Unreal groom attributes `groom_guide` (uniform, every 12th curve), `groom_group_id` (uniform, 0 for the first half, 1 for the second) and `groom_color` (vertex, (0.1, 0.05, 0.02) at the root to (0.3, 0.15, 0.07) at the tip) |
| `alembic_bspline.abc` | ICurves `fringe` at the top level: 320 cubic B-spline curves of 6 points from x = -8 to 8, each from (x, 170, 9) stepping (0, -3, 0.5); constant `width` 0.008 |
| `alembic_animated.abc` | ADR-2312: ICurves `swing` at the top level with a uniform 24 fps time sampling, 24 samples: 12 linear guide curves (`groom_guide` 1) of 5 points hanging 10 cm from a 10 cm circle at y = 160, each point moved along +X by 2 sin(2 pi f / 24) cm times its distance down the curve over the curve's length; constant `width` 0.008 |

`fit_head_a.obj` and `fit_head_b.obj` (metres) are UV spheres of 288 vertices standing in for two heads of the same topology: radii (0.09, 0.11, 0.1) centred at y = 1.6 and (0.1, 0.12, 0.095) at y = 1.62. `tests/cli/groom_fit_smoke.cmake` fits the imported `alembic_linear_guides` groom from one to the other with `gamut groom-fit` (ADR-2309); they were written by a few lines of Python, not `generate.cpp`.
