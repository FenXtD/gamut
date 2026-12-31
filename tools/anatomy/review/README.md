# MIMIC visual review tools

Developer tools for looking at MIMIC bodies closely. Many of the worst defects so far were found by
eye with these, not by any test.

Developer tools for reviewing MIMIC bodies by eye. CMake does not build them, and CI does not use them.

- `mimic_dump.cpp` writes bodies as small `.bin` files. Each argument is `NAME=SPEC`. SPEC is a
  `.gbody` path, `seed:N`, `preset:ID` or slider settings such as `frame=0.5,thigh_side=5`.
  Add `@expr=w,...` to apply expressions at those weights, for example `seed:0@eyeBlinkLeft=0.5`.
  Add `~age=N` (before any `@`) to build that design as a child (ADR-2490). The child review set:
  `mimic_dump /tmp/rv f6=preset:average_female~age=6 f9=preset:average_female~age=9 f12=preset:average_female~age=12
  m6=preset:heavy_male~age=6 m9=preset:heavy_male~age=9 m12=preset:heavy_male~age=12`, rendered with `"views":["front","three"]`.
  Next to each `NAME.bin` it writes `NAME.parts`, one line per material part
  (`name first count r g b a`).
- `render.py` draws contact sheets from those files with a per-pixel depth buffer and smooth
  shading, welding UV-seam duplicates. Use this one: an earlier painter's-sort renderer drew false
  slivers at folds. When there is a `NAME.parts` file, each part takes its own colour (skin stays
  light grey) and transparent parts such as the cornea are not drawn. Views are `front`, `side`, `back`
  and `three` (three-quarter, 35° towards the body's left; use it for the chest fold). Review eyes with a close
  front view of each blink and gaze expression.
- `mimic_look.cpp` (ADR-0613) bakes a body's materials and renders a textured, normal-mapped,
  GGX-lit perspective view of the face as PPM: `mimic_look OUT.ppm seed=5 tone=0.7 yaw=40
  size=4096 dist=0.3 expr=jawOpen:0.5 maps=DIR` (`maps` also writes the baked textures). `pitch` tilts the view, `tx`/`ty` shift the
  target sideways and up (default -0.03 m), `w`/`h` set the image size and `ss` the supersampling (default 3); translucent parts (cornea, tear line) are blended in a second pass;
  for an eye and lash close-up use `dist=0.16 ty=0 w=500 h=300`. `asym=STRENGTH[,SEED]` turns on natural
  left-right asymmetry (ADR-0648); `posefit=0` shows a `pose=` preset without the arm fit (ADR-0649); `clay=1` renders the skin neutral grey (keeping its normal and roughness maps) to judge shape alone. Build it like `mimic_dump`, adding
  `-pthread` and `-Iengine/groom/include`. `fibres=1` (ADR-0784) grows the scalp hair as about 100 000 fibres
  (ADR-0783) and draws them with deep opacity shadows and exact sub-pixel coverage instead of the hair cards; tune with
  `fibre_density`, `fibre_radius` (mm), `hair_bm`, `hair_bn`, `hair_tilt` (degrees), `hair_ms` and `hair_shadow`.
- `mimic_wardrobe.cpp` (ADR-1700) dresses presets in outfit presets and counts garment vertices inside the skin per pose:
  `mimic_wardrobe OUT_DIR presets=mean outfits=casual,winter poses=a_pose,squat drape=1 dump=1` (`dump=1` writes
  `NAME.bin`/`NAME.parts` of the posed body for `render.py`). Build it like `mimic_dump`.
  The long-garment review set (ADR-2430): `mimic_wardrobe OUT_DIR presets=average_female,average_male,slim_female,heavy_male
  outfits=skirt,dress,dress+robe+belt poses=rest,stride,seated,t_pose correct=1 dump=1` (an outfit that is not a preset is a
  `+`-joined list of garment names; `seated` turns both thighs 86 degrees forward).
- `mimic_tissue.cpp` (ADR-0744) runs the soft-tissue review scenes (rest, walk, reversal, jump, face)
  under off, conservative and lively profiles: `mimic_tissue OUT_DIR [seed=N] [preset=ID] [cell=300]` writes
  `metrics.csv`, `metrics.md`, a side-view offset heat sheet `heat.ppm` and peak curves `curves.ppm`.
  Build it like `mimic_look`.

```sh
cmake --build build/rel --target gamut_anatomy
g++ -std=c++23 -O2 -Iengine/anatomy/include -Iengine/core/include tools/anatomy/review/mimic_dump.cpp \
    build/rel/engine/anatomy/libgamut_anatomy.a $(ls build/rel/engine/core/*.a) -o /tmp/mimic_dump
mkdir -p /tmp/rv && /tmp/mimic_dump /tmp/rv mean=seed:0 asym=upper_arm_side=4,thigh_side=5
python3 tools/anatomy/review/render.py '{"dir":"/tmp/rv","names":["mean","asym"],"out":"/tmp/rv/sheet.png","views":["front","back"]}'
```

Review each change against the mean body and the slider extremes, front, side and back, and zoom
into the joints a control touches (knee, ankle, groin, armpit, chest fold). Shading that also shows
on the unmodified mean body comes from the base mesh, not from the change being reviewed.
