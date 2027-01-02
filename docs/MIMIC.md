# MIMIC Human

MIMIC Human is the base body every Gamut digital human starts from. It is measured, validated and
tested to the millimetre, and it is still not as good-looking as it wants to be. How it compares
with Epic's MetaHuman, with before-and-after renders and a roadmap, is in
[MIMIC_VS_METAHUMAN.md](MIMIC_VS_METAHUMAN.md).

MIMIC Human is Gamut's high-fidelity digital-human base model. It sits beside the
Gamut Anatomy mannequin generator and produces the same `anatomy::Body`, so skinning,
poses, measurements, validation, face expressions, GLB export and the starter clips work on it
unchanged.

MIMIC is the name Gamut's digital-human work has had from the start (see
TECHNOLOGY_REGISTRY.md). It doesn't stand for anything yet. Suggestions welcome.

## What it is

| | |
|---|---|
| Source | Meta's Momentum Human Rig (MHR) v1.2.2, LOD1, Apache-2.0 ([upstream](https://github.com/facebookresearch/MHR), [paper](https://arxiv.org/html/2511.15586)); see [third_party/mhr/NOTICE](../third_party/mhr/NOTICE) |
| Surface | 26,809 positions (27,989 after UV seam splits), 53,614 triangles (MHR LOD1's 18,439 positions with the forefoot refined for the toes, and reshaped from the MakeHuman CC0 forefoot, the fingertips for the nails, and the navel and nipples), one closed, manifold surface with a sculpted mouth cavity and eyelids |
| Identity | 45 components learned from scans: body 0-19, head 20-39, hands 40-44 (roughly unit variance; -3..3 covers the population) |
| Face | 72 FACS-style expression shapes; all 52 ARKit shapes are built from them |
| Skeleton | Gamut's 60-joint starter layout (Humanoid, fingers with three joints each, eyes, jaw, twist joints); MHR's 127-joint skin is remapped onto it |
| Rest pose | The starter A-pose. Elbow, knee and finger hinge axes match the starter clips, so every starter clip, controller, socket and ragdoll drives a MIMIC body |
| Joints | A regressor places each joint from the surface, so the skeleton follows identity changes (MHR's own skeleton does not) |
| Asset | `engine/anatomy/data/mimic_lod1.bin`, 5.7 MB, embedded in `gamut_anatomy` |

## Using it

```cpp
#include "gamut/anatomy/mimic.hpp"
namespace mimic = gamut::anatomy::mimic;

mimic::Params p;
p.identity[0] = 1.2f;    // body component 0
p.identity[20] = -0.8f;  // head component 0
p.height_cm = 178.0f;    // 0 keeps the identity's natural height
gamut::anatomy::Body body = mimic::generate(p);                 // about 1 ms
auto shapes = gamut::anatomy::expressions(body);                // 52 ARKit shapes, about 270 ms
gamut::anatomy::write_glb(body, "hero", clips_from, colour);    // same as mannequin bodies
```

### Proportions

`p.proportions` holds MHR's 68 skeleton proportion parameters (`mimic::proportions()` lists name,
min and max; `mimic::proportion_index("uparms")` finds one). They scale bones, not the surface
shape: spine, neck, shoulder width, upper and lower arms, hands, hip width, upper and lower legs,
foot length and every finger segment per side (`l_index2_length`, `r_thumb1_offset`, ...). Values
are clamped to MHR's limits. Two conventions come straight from MHR:

- `uparms +1` lengthens the upper arm by about 10 cm, `neck_length +1` the neck by 10 cm, and
  `shoulder_width +1` widens each side by 8.4 cm.
- Finger `<finger>k_length` and `foot_length` are negative-is-longer: `l_index2_length +0.2`
  shortens the knuckle-1-to-2 bone by 2 mm, `foot_length +0.1` shortens the foot by 8.5 mm.

One range is a Gamut extension: MHR pins `scale_ankle_height` at 0; the bake opens it to ±0.1 so the
foot-length slider can keep the ankle where it is (the verifier covers it like every other
proportion).

`l_hands`/`r_hands` scale the whole hand (and finger joints) about the wrist by \(2^s\), exactly as
MHR does, with a baked blend band at the wrist.

### Local girths

MHR's identity space cannot change the neck, upper arm, calf or ankle on their own (each moves the
whole body), so `p.girth[mimic::Girth::Thigh]` and its siblings (neck, upper arm, forearm, wrist,
thigh, calf, ankle; `mimic::girth_names()`) scale the surface radially about the limb bone, both
sides, as a fraction of the radius (−0.3 to +0.5). The effect is the vertex's skin weight on that
limb (smoothly saturated) times a window along the bone (a raised-cosine bump over the tape's span,
or for the neck a plateau with cosine ramps), so the surface stays smooth and the joints do not
move. A girth moves its own tape by the requested amount and every other measurement by 0-1 %.

`p.girth_side[g]` makes the two sides differ: the left limb (+x) uses `girth + girth_side` and the
right one `girth - girth_side`. Each side is clamped to −0.3 to +0.5, and `girth_side` itself to
±0.2. In `.gbody` it is `girth_side.<name>`. Each side matches a symmetric body at that girth
exactly (under 1e-6 m), except that groin vertices skinned to both legs blend the two thighs (up to
1.2 cm). The bust's two mounds follow it too; the neck ignores it. MHR's arm and leg lengths are one
parameter for both sides, so lengths stay symmetric, apart from the per-side hand and finger
proportions.

`p.asymmetry` (0-2, default 0) and `p.asymmetry_seed` add natural left-right asymmetry: a
seeded pattern of per-side face-shape offsets, blended at the facial midline, plus per-side girth
offsets added to `girth_side` (the dominant arm, right in about 9 of 10 patterns, is 0.4-2 % larger;
thighs, calves, ankles and the bust differ slightly). At strength 1 the face mirror RMS is 0.6-1.0 mm,
matching 3D surveys of adult faces. `random()` uses strength 1; presets and `Params{}` stay symmetric.
In `.gbody` the keys are `asymmetry` and `asymmetry_seed`; on the command line `--asymmetry
STRENGTH[,SEED]`.

`Girth::Bust` (`girth.bust` in `.gbody`) is not radial. MHR's 20 body components change bust
projection by at most 1.7 cm over ±2σ, so Gamut adds two mounds, each centred on the body's own
bust point (the most forward point 5-14 cm off the midline, 2-16 cm above the Chest joint). Positive
values grow a breast: the footprint is narrower towards the sternum than towards the armpit
and is centred 1.5 cm below the bust point. The upper pole is a straight to slightly concave slope, and the
convex lower pole ends at an inframammary fold. It is
masked away from the arms, neck and back, and fades on surfaces that face down. A surface distance
(Dijkstra on mesh edges) gates it, so skin behind a fold, such as the belly under a full bust,
never moves through it. +0.5 (the clamp) projects about 6 cm and adds about 7 cm of chest; −0.3
flattens about 1.8 cm with a \((1-r^2)^2\) field. The `bust` slider drives it (+1 is about 5.4 cm) and
so does the feminine side of `frame` (−1 reaches the clamp). The female presets (frame −0.6) stand
4.0-4.6 cm in front of the sternum, inside the published 4.3 ± 1.1 cm for young women
(female_chest.jpg). Generation with a bust takes about 1.5 ms instead of 0.7 ms.

The chest is refined to about 1 cm edges at load, but the new positions are edge
midpoints of MHR's 15-36 mm template facets, and the identity shapes are linear, so the refined
surface keeps those facets. Before the girths and the bust, a Taubin smoothing (16 pairs of a
shrinking and an inflating Laplacian step, λ 0.5 and μ −0.53) runs over the front chest from 4 to
31 cm below the neck and 15 cm either side of the midline, faded at the edges. Its band
and weights are fixed on the template, so it is the same linear operator on every body and costs
about 0.8 ms. Without it the old edges shaded as ridges and creases across the lower poles
(chest_facets.jpg).

MIMIC is one body. The presets are saved slider positions (`leading_male` and `leading_female` also store a designed head
identity and face shapes, comparisons: man, woman), and every slider reshapes the same mesh,
so detail is checked across slider settings rather than built per body. Surface landmarks
(`mimic_body_detail.cpp`) add what the scan average smooths away: the jugular notch,
sternocleidomastoid, clavicles and the fossae above and below them, the spinal furrow, C7, erector
spinae, sacral dimples, the scapula's medial border, inferior angle and spine, the olecranon, the
patella and its tendon with the hollows beside them, vastus medialis, and the malleoli with the
hollows beside the Achilles tendon. Each is a joint-anchored capsule of 2-6 mm, scaled with the
body's limb and torso lengths, displaced along the skin normal where the skin faces the feature's
view and is weighted to its joints. Their strength follows soft-tissue depth against the mean body,
so sliders that add fat soften them (gone at 1.25 times the mean depth). The jugular notch is about
13 mm deep on the mean body and 8.5 mm on slim_female, and the heavy presets are unchanged
(landmarks.jpg). The pass costs about 1.5 ms.

The navel and the nipple-areola complexes sit on patches refined at load (three more
levels around each site) and are sculpted as height fields: the navel as a funnel in a shallow dish
with a hood over the upper rim on feminine settings and the lower rim on masculine ones (8-11 mm deep
on the presets, deeper with soft tissue), the nipple as a flat-topped cylinder on a low areola dome
(feminine 40 mm areola and 13 mm nipple, masculine 27 x 19 mm and 7 mm). The bust mound is centred on
the nipple. Four Creator sliders, Areola, Nipple, Navel and Landmarks (`Params::detail`,
`detail.NAME` in the text format), scale them; the masculine-feminine form follows the frame slider
(micro_detail.jpg). They are geometry only so far: no
areola pigment or Montgomery glands in the skin maps.

### Face shapes

MHR's twenty head components (identity 20..39) change the whole head at once, so
`p.face[mimic::FaceShape::NoseWidth]` and its siblings (`mimic::face_shapes()`) refine one feature
at a time. Each value is -1 .. 1, both sides
together:

| Group | Controls (peak at +1, 63 mm eye spacing) |
| --- | --- |
| Nose | `nose_width` (4 mm per side), `nose_length` (5 mm, tip down), `nose_projection` (5 mm), `nose_bridge` (4 mm) |
| Cheeks | `cheekbones` (3.9 mm out and forward), `cheek_fullness` (3 mm) |
| Jaw | `jaw_width` (5 mm per side), `chin_projection` (5 mm), `chin_height` (5 mm, down), `chin_width` (2.6 mm) |
| Mouth | `upper_lip`, `lower_lip` (2.4 mm pout), `mouth_width` (2.6 mm per corner) |
| Brow | `brow_ridge` (2.9 mm), `forehead` (4 mm) |
| Eyes | `eye_spacing` (3 mm per eye), `eye_height` (3 mm), `eye_depth` (3 mm back), `eye_tilt` (canthal tilt, 1/6 rad, 3 mm peak), `eye_size` (8 % larger eyeball and eye region), `eye_open` (lid aperture: upper lid up 2.5 mm, lower lid down, eyeball unchanged) |
| Eyelids | `lid_fold` (+1: a full upper lid, 2.6 mm forward over the crease, with an epicanthic fold over the inner canthus and the baked crease gone, as in many East Asian faces; -1: a hollow, deep-set lid, 2.4 mm back, with a higher, deeper crease); `lid_crease` (ADR-2666; +1: a defined double-lid crease, the fold above it 0.4 mm forward and 0.15 mm down over it, the pretarsal skin 0.1 mm back and the baked crease shadow 2.4 times as strong; -1: a hooded lid, the fold 0.4 mm down over the crease, which fades to a fifth. The landmark photo fit leaves it alone) |
| Nose detail | `nostril_flare` (2.4 mm per side), `nose_tip` (2.6 mm up, rotating the tip), `nose_hump` (3 mm) |
| Mouth detail | `mouth_corners` (2 mm up), `mouth_height` (3 mm up), `philtrum` (1 mm deeper) |
| Face detail | `cheek_hollow` (3 mm in), `chin_cleft` (1.2 mm), `temples` (2.8 mm out), `double_chin` (3.2 mm) |
| Age | `face_age` (+1: soft tissue of about 75 — jowls 3.6 mm down beside the chin, the malar pad 3 mm lower, thinner lips set back with a longer upper lip and down-turned corners, lower-lid bags, a lower outer brow, hollow temples and a drooping nose tip; -1 lifts and fills the same regions; 4.2 mm peak). Pair it with `look.age` for the skin |
| Ears | `ear_size` (15 % larger about the ear's root, 6.4 mm peak), `ear_protrusion` (+1 turns the ear 15 degrees off the head, -1 lays it flatter; about 10 mm peak) |

`p.face_side` sets the sides apart, as `girth_side` does for the limbs: the face's left
half (+x) takes `face + face_side` and its right half `face - face_side`, each -0.5 .. 0.5, blended
across the midline (`face_side.<name>` in `.gbody`, `faceside=name:v,...` in `mimic_look`). The
eye-region shapes move each eye joint on its own side; the eyeball's size stays shared.
Comparison: docs/images/mimic/face_side_2026-12-24.jpg.

Each control is a smooth \((1-r^2)^2\) bump centred on a landmark found on this face (nose tip,
mouth rim, chin, cheekbones, jaw angles, brow) and scaled by its eye spacing; frontal features use an
ellipse in the face plane gated by depth so the field follows the surface. The eye sockets, the back
of the head and the joints never move; the eyes, lashes, brows and mouth interior are fitted
afterwards and follow. In `.gbody` it is `face.<name>`; on the command line
`gamut body --model mimic --face-shape nose_width=0.5,chin_projection=-0.3`. The four eye shapes
 are different: they move the eye joints, and each eye's lids and socket move with the
eyeball as one piece (a rigid 17 mm core blending out by 30 mm), so the lids keep clearing the eye.
`eye_size` scales the same region about the eye joint and grows the eyeball with it, so
the lids still rest on it. The lid fold is one control (no separate crease height or epicanthus strength), and the ears have size and protrusion only (no pointed ear).

The `face_character` slider (-1 feminine .. +1 masculine) changes the face's sex
characteristics on its own, independent of the body's Frame: head shape from MHR's identity space
plus the eye, nose, jaw, chin, lip, cheekbone and brow-ridge face shapes and the brow groom. The
female presets carry -0.5. MHR's head component 20, which carries most of the feminine look, is
mostly a smaller head. The feminine side therefore also adds `head_size` (0.9 per unit) and sets
`head_size_in_height`, so the head stays adult-sized: vertex to menton is 206 mm at 0 and 201 mm at
-1 for 164 cm (it was 182 mm). The body still stands at its pinned height (ADR-2651).

### GNM head shape

`p.gnm` carries Google's GNM v4.0 head space onto MIMIC's head, so its 170 scan-learned skull and
face components can be combined with MHR's identity and every MIMIC face system.
Values are in standard deviations (-20 .. 20, `mimic::kGnmLimit`; -3 .. 3 covers most of the population, and GNM's sampler reaches about 8 on head components), in
`mimic::gnm_identity_names()` order: the OpenXR variant's `head_000` .. `head_112`, `eyes_000` ..
`eyes_002` and `teeth_000` .. `teeth_009`, then the HEAD variant's `head_113` .. `head_169` and
`teeth_010` .. `teeth_079` (253 in all, ADR-2630). This is the full identity GNM's prediction,
fitter and semantic sampler produce; `gnm::identity_from_head_variant` converts from GNM's own order.

GNM's mean head is registered once onto MIMIC's mean head with a similarity transform. The start
comes from the eye joints, followed by ten trimmed ICP iterations that search pitch and solve
scale and offset in closed form. Each MIMIC head position (Head, Jaw and eye skin weight above zero)
is then tied to its closest point on GNM's skin. `mimic::gnm_fit()` reports the result: 5,749
positions, 95.5 % of them trusted (within 3 mm with agreeing normals, fading out at 12 mm), 1.44 mm
RMS, scale 1.014 and pitch -0.19°. The match also compares how each point moves under jawDrop and
the two eye closures in both models, so where the closed lips and lids touch, lower lip
binds to lower lip and upper lid to upper lid.

For a body, every tied position moves by GNM's offset at its point, rotated and scaled to the
face's eye spacing. Untrusted positions (mouth cavity, socket, ear backs) take their neighbours'
smoothed offsets, and the offset fades out down the neck with the head skin weight. The eye
joints move with GNM's eye joints. This runs after MHR identity, proportions and micro detail and
before the face shapes. Eyes, lids, lashes, brows, teeth, ears, hair, beard, face joints and
expressions are then fitted to the GNM-shaped head as usual.

Three standard deviations of `head_000` move the head by up to about 26 mm, and nothing below the
neck moves. The HEAD-only components `head_113` .. `head_169` are finer (at most 0.30 mm per
standard deviation). GNM's `teeth_*` and `eyes_*` components move only GNM's own teeth and eyeballs (the
eye ones by about a millimetre, with no joint motion). MIMIC builds its own, so those values are
saved but change nothing. Building the correspondence takes about 0.4 s, once per process and only when a body first uses GNM values, and a
non-zero `gnm` adds about 50 ms to `generate()`.

In `.gbody` the values are `gnm.<name> value` lines (by name, so files from before ADR-2630 load
unchanged), in the Creator the GNM head card (Sample GNM head from GNM's own semantic identity decoder by sex, population and seed; Mirror and Symmetrize through GNM's least-squares mirror operator; Reset GNM; and a slider per head component, grouped under the face region it moves most), and on the command line
`gamut body --model mimic --gnm head_000=2,head_004=-1.5` (`gamut body --model mimic --list`
prints the names and the fit). The design tools treat them as part of the Head feature: `mix()`,
`inherit()` and `exaggerate()` blend them, and `random()` leaves them at 0.

### GNM capture

A video of a face becomes MIMIC face animation through GNM Prediction (ADR-2632). GNM's own GMR
and landmark models run outside Gamut, in `tools/anatomy/face_capture/gnm_capture.py` (it needs
`google-gnm`, `ai-edge-litert`, `opencv-python-headless` and GNM's model files from Hugging Face,
none of which Gamut links), and write a `gamut.gnm_capture` track. `--face take.gnmcap` and every
other face import read it: each frame's PCA expression becomes the 68 FACS weights through GNM's
own learned expression mapper, run in C++ and matching Google's LiteRT output to 2.4e-6 (ADR-2633;
`CaptureSolveOptions::pca_to_facs = Fit` uses the least-squares skin fit instead), those are fitted to
the 52 ARKit channels (the eyeLook channels come from the captured eye joints and are kept out of
the skin fit, so gaze is applied once), channels are One Euro filtered, and frames the tracker
lost hold the last pose for 0.25 s and then ease to neutral over 0.5 s. `gnm::solve_capture` also
returns the head and neck rotations relative to a calibrated neutral and one consensus identity
for the take (the median over tracked frames). On GNM's sample clip the solve costs about 1.1 ms per
frame; GMR itself took 6.1 s per frame on 2 CPU cores, so capture is offline.

### GNM expressions

`p.facs_source = mimic::FacsSource::Gnm` makes the face move like GNM. `facs()` and so
`expressions()`, the GLB morph targets, live faces and the face rig take their skin shapes from
GNM v4.0's 68 expression shapes, carried onto this head through the same correspondence as `p.gnm`
and scaled to its eye spacing. The rest body is unchanged. MIMIC's eye, mouth interior, lash,
adnexa, brow and beard passes run on the GNM shapes as they do on MHR's, so the eyeballs turn, the
lids clear them, the lower teeth and tongue follow the jaw fitted from the skin, and the lashes,
brows and beard ride along.

GNM's tongue shapes move its own tongue mesh, so the six tongue shapes stay MHR's. MHR's four
`lipsToward_*` quadrants share GNM's single `lips_toward` equally, so recipes that sum them
(mouthClose) get it once. GNM's shapes are its own performance: its smile parts the lips less than
MHR's and its eye-look lid follow is smaller. The shapes are built once per process when first
used (about 0.4 s), and `facs()` on a GNM-sourced body then costs the same as on MHR's.

In `.gbody` it is the line `facs_source gnm`, in the Creator the GNM expressions checkbox on the GNM
head card, and on the command line `gamut body --model mimic --expressions gnm`. It combines freely
with `p.gnm` for a GNM head that also moves like GNM.

### Brows

`p.brows` (a `BrowShape`) grooms the strand eyebrows: `density` (0.2 .. 1.6 times 650
hairs per brow), `thickness` (0.5 .. 1.4), `arch` (-1 flat .. 1 high; 4 mm rise at 0), `length`
(0.6 .. 1.5 times the hair length), `height` (-1 .. 1: the whole brow 5 mm lower .. higher)
and `tail` (-1 .. 1: the lateral end 3 mm higher .. lower). The painted brow under the strands follows the same arc. In
`.gbody` it is `brow.<name>`, in the Creator the Brows card, and on the command line
`gamut body --model mimic --brows density=0.6,arch=0.5`.

ADR-1365 adds `inner` (-1 .. 1: the medial head 4 mm farther from .. nearer the nose; -17 mm from the
eye centre at 0) and `outer` (-1 .. 1: the tail ends 6 mm shorter .. longer; +24 mm at 0), and
`p.brow_side` (a `BrowSide`): left-minus-right thickness (±0.2), arch, height, tail, inner and outer
(±0.5). The character's left brow grows from `brow_for_side(brows, brow_side, 0)` = brows + brow_side
and the right from brows − brow_side; density and hair length stay shared, so both brows keep the
same hair count. The painted under-tone follows each side's arc. In `.gbody` it is
`brow_side.<name>`, in the Creator the Brows card's Per side checkbox, and on the command line
`--brow-side arch=0.3,height=0.2`. The design tools treat it as an asymmetry channel: Mirror
symmetric clears it, Flip negates it and `random()` leaves it at 0.

Each brow draws its own hair stream (ADR-1513), so the two brows are not mirror copies even with
`brow_side` at 0. Density wanders along the brow in two slow waves, about 3 % of hairs are short
strays rooted up to 1.5 mm outside the band (mostly below it, toward the lid), and about 6 % grow
up to 15 degrees off the local direction. The hair count per brow is unchanged.

### Genitals

`p.genitals` (a `Genitals`) adds anatomical female external genitalia, the perineum and the anal
verge. It is **off by default** (`vulva` 0): the groin keeps the scan template's smooth surface.
`vulva` (0 .. 1) sets the strength, and the detail is never applied to a body generated shorter than
`kGenitalMinHeightCm` (140 cm), as MIMIC is fitted to adult scans. The shape controls are
`mons`, `labia_majora`, `labia_minora` (-1 hidden in the cleft .. +1 protruding past the labia
majora), `clitoral_hood`, `clitoris`, `anus` and `pigment` (-1 .. 1 each). The defaults follow
published adult averages (labia majora about 80 mm, labia minora about 42 mm long, glans about
5 mm, perineum 21-31 mm). In `.gbody` the controls are `genitals.<name>` lines. Bodies with the detail
on are built on a refined-groin variant of the template (64,570 vertices instead of 57,517), so
their topology differs from the same body with it off; bodies without it are unchanged.

### Render subdivision

`subdivide(body, levels, &stencil)` turns the 25-40 mm cage into a smooth render mesh, as the
SubD levels of Character Creator and Daz Genesis do. Level 1 quadruples the skin, eye sockets and mouth
cavity (150,553 vertices, about 0.1 s) and level 2 quadruples them again (527,435 vertices, about
0.4 s). Eyes, teeth, lashes, brows and hair are unchanged. The smoothing keeps the body's measurements (girths within
0.5 cm) and keeps lip and eyelid rims sharp. Cage vertex k stays vertex k, so LODs and landmarks still apply.
Do everything else first (bake, hair, dress, LODs, expressions), then subdivide, and carry shapes
across:

```cpp
Subdivision st;
Body hi = subdivide(body, 1, &st);
auto shapes = subdivide_expressions(st, expressions(body)); // 52 ARKit shapes on `hi`
auto off = st.apply(cage_offsets);                          // e.g. pose_correctives output
```

`expressions`, `facs` and `pose_correctives` return nothing for a subdivided body.

### Sliders, presets and Generate

`mimic::Sliders` holds 33 creator sliders (`mimic::sliders()` lists name, label, group, unit and
range; positive is always bigger or longer). `mimic::from_sliders(sliders, base)` adds them to a
raw `Params`:

| Group | Sliders |
|---|---|
| Body (−1..1) | `frame` (feminine to masculine), `fullness`, `muscle`, `bust`, `seat`, `torso_depth`, `knees`: humanoit's identity recipes (`third_party/humanoit`, MIT) |
| Measurements (cm) | `chest`, `waist`, `hips` (identity only, the other measurements and height held), `shoulder_width` (identity and proportions, everything but height held), `arm_length`, `inside_leg`, `torso_length` (proportions only, the other lengths held, height follows), `neck`, `upper_arm`, `wrist`, `thigh`, `calf`, `ankle` (local girths, calibrated on the mean body) |
| Lengths | `hand_size` (%), `foot_length` (cm, ankle height held), `thumb_length` ... `pinky_length` (cm, both sides); `forearm` (% girth) |
| Asymmetry (left minus right) | `upper_arm_side`, `thigh_side`, `calf_side` (cm of tape, half to each side through `girth_side`), `forearm_side` (% girth), `hand_side` (% hand size through `l_hands`/`r_hands`) |

Directions for the measurement sliders are a central-difference Jacobian at the mean body, worked out
once on first use (about 0.7 s); after that `from_sliders` is microseconds. Measured on the mean
body: each measurement slider moves its own tape to within 6 % of the requested centimetres, and no
other measurement moves more than 15 % of that (shoulder width 7 %, arm length 14 %, the local girths
0-1 %).

`mimic::presets()` has 14 starting points (`mean`, `average_male`, `average_female`,
`athletic_male`, `athletic_female`, `heavy_male`, `heavy_female`, `slim_male`, `slim_female`,
`bodybuilder`, `tall_lean`, `petite`, `stocky`, `long_limbed`). `mimic::random(seed, spread)` is a
reproducible Generate: identity components drawn from \(N(0, 0.8\,\mathrm{spread})\) and clamped to
±2.5σ, plus small symmetric proportion changes, face shapes from \(N(0, 0.3\,\mathrm{spread})\)
clamped to ±0.8, a brow groom around the default, and natural asymmetry at strength 1
with its own pattern seed. These later draws come after the body's, so a seed's identity
and proportions are what they were before face shapes existed. The `athletic_female` preset is lean and
visibly trained (ADR-1508): muscle 0.95 and fullness -0.8 with a flat belly, a waist 4.5 cm, hips
3.5 cm and thighs 3.5 cm under the average, a centimetre more shoulder width and calf, a little seat,
landmark relief at 0.5 and slightly leaner cheeks, so the deltoids, abdominal wall and quadriceps
read under the studio key.
`mimic::random_look(seed, keep)` is the matching random appearance: skin tone, warmth,
flush, freckles, stubble, iris and hair colours weighted by the tone, and a hair style, length and
density (`gamut body --random-look SEED`).

### Creator and CLI coverage

Every MIMIC control is reachable from the Creator and from `gamut body --model mimic`:

| Control | Creator | CLI |
|---|---|---|
| Detail sliders (`areola`, `nipple`, `navel`, `landmarks`, `ptosis`) | Detail card | `--slider` |
| Limb asymmetry sliders (`upper_arm_side` ... `hand_side`) | Limb sides card | `--slider` |
| `SkinDetail` fields no slider drives (`cleavage`, `bust_height`, `glutes`) | rows in the Detail card | `--detail name=value` |
| Per-side face shapes (`face_side`) | Face card, Per side checkbox: a left-minus-right row under each shape (rows already set always show) | `--face-side name=value` |
| Genitals (adults only) | Anatomical detail card, collapsed; the shape rows appear once Anatomical detail is above 0 | `--genitals name=value` |

`mimic::detail_controls()` lists the ten `SkinDetail` fields with their `.gbody` names, labels and
whether a slider also drives them (`slider`). `gamut body --list --model mimic` prints it and the
genital controls.

### Heritage

`mimic::heritage_design(mix)` and `mimic::heritage_look(mix, keep)` make a whole person from a mix
of ancestral regions, for users who do not sculpt. `mimic::heritages()` lists 15: West, East,
Southern and North African; Northern, Eastern and Southern European; Middle Eastern, South, Central,
East and Southeast Asian; Indigenous American; Pacific Islander; Aboriginal Australian.
`HeritageMix` holds a relative weight per heritage (any mix, for mixed heritage; weights are
normalised), `sex` (-1 female .. +1 male), `strength` (0 .. 1.5, how strongly the averages show),
`variation` (0 the blended average face .. 2) and the person's `seed`.

Each heritage is a population average from published anthropometry, not a type: moderate face-shape
offsets (nose width, bridge, projection, hump and tip, nostril flare, lips, cheekbones, jaw and chin,
brow ridge, eye depth, spacing and tilt, the upper-lid fold) after Farkas et al. 2005, adult heights
after NCD-RisC 2016, relative leg and torso length after Bogin and Varela-Silva 2010, skin tone and
warmth ranges after Jablonski and Chaplin 2000, iris and hair colour palettes, and the share of
straight, wavy, curly and tightly coiled hair after Loussouarn et al. 2007. The individual variation
of `random()` stays on top at full size, because the variation inside any population is larger than
the difference between population means; the averages shift where faces start, and two people of
the same heritage still differ. Stylisation shapes stay at 0.

The look draws skin tone and warmth in the blended range, iris and hair colours from the blended
palettes, a hair texture and then a style that suits it and the sex (coily hair gets afro, curly,
buzz, crop or ponytail styles with a tight curl; straight hair never curls), freckles, brow density
and, for men only, stubble and facial hair as often and as dense as the heritage's beard growth.
Nothing about heritage is stored: the result is an ordinary `Design` and `Look`, saved and edited
like any other. `gamut body --model mimic --heritage west_african=0.5,east_asian=0.5 --seed 7
--sex 0` makes one from the command line (`--spread` sets the variation; `--list` lists the names),
and the Character Creator's Heritage card blends live: every change regenerates the same person with
the new mix, and New person draws another.

A `mimic::Design` (raw params plus sliders) saves as `.gbody` text (`mimic::write_text`,
`mimic::parse_text`): a `model mimic` line, then `height`, `identity.<name>`, `proportion.<name>`,
`girth.<name>` and `slider.<name>` lines with only non-default values. Unknown keys are errors with
the line number. Mannequin `.gbody` files still load in `gamut body`, which picks the model from the
file.

### Eyes

Every MIMIC body has open eyes. The skin's flat eye covers are removed. Each opening is
closed behind the lids by a socket, and a procedural eyeball sits in it. The eyeball has a
sclera, an iris with a pupil, and a clear corneal lens. It is skinned to `Eye.L` or `Eye.R`, so
turning those joints aims the eyes. All of this geometry is Gamut's own; none of it comes from
MHR or MetaHuman.

- **Parts.** `Body::parts` lists the material ranges of `Body::indices`, in this order: `skin`,
  `eye_socket`, `eye_sclera`, `eye_iris`, `eye_pupil` and `eye_cornea`. The GLB has one
  primitive and material per part (`<name>_Skin`, `_EyeSocket`, `_EyeSclera`, `_EyeIris`,
  `_EyePupil`, `_EyeCornea`). The cornea is alpha-blended. Tape measurements use only the skin. The socket lining, seen as the waterline between the lid and the eyeball, is a deep wet pink (base colour 0.50, 0.16, 0.15; ADR-1551).
- **Sizes.** The sclera radius is 12 mm × `model_scale`, and it is smaller only when the head
  is too small for it. The eyeball centre is 1.2 mm in front of the eye joint, the pivot it turns
  about. The cornea's apex is about 13.4 mm in front of the centre, and the iris is 11.8 mm across.
- **Optics (ADR-1509).** The iris is a relief, not a disc: its root sits 0.45 mm behind the
  limbus in a gutter, the ciliary zone rises to the collarette ridge and the pupillary zone bows
  forward over the lens, so the pupil margin stands 0.5 mm in front of the root, just behind the
  cornea. The pupil is a short ruff wall turning 0.3 mm back into the anterior lens capsule, a
  10 mm dome, instead of a flat black disc. The baked eye map paints the stroma's layers
  (interwoven radial trabeculae, the zig-zag collarette between a darker pupillary zone and the
  ciliary zone, crypts of Fuchs, contraction furrows, pigment flecks, the crenellated pigment ruff
  and the limbal ring) and a matching `EyeNormal` relief map; the sclera is slightly blue near the
  limbus and warmer toward the canthi, with conjunctival vessels from the canthi that taper toward
  the cornea, and a tear-film roughness of 0.14. A soft grey-brown limbal ring about half a
  millimetre wide sits just outside the iris edge on the sclera (ADR-1532), so the iris reads as
  set into the eye rather than painted on it. The GLB cornea declares
  `KHR_materials_transmission` (1.0) and `KHR_materials_ior` (1.376); the review renderer refracts
  through it into the aqueous (IOR 1.336, screen-space march against the opaque depth, `refract=0`
  turns it off), so the iris shifts and magnifies with the view. The cornea's rim tucks onto the
  sclera just past the limbus, so no seam shows.
- **Lids.** The lid margins are drawn onto the eyeball by up to 3 mm, then every skin vertex is kept
  0.3 mm outside the eye at rest, in every expression, and for any gaze within 30°. In each
  expression the socket follows its lid.
- **Counts.** See the mouth below for the totals. `mimic::info()` still describes the skin
  alone (19,455 vertices).

### Mouth

Every MIMIC body has an open mouth with teeth, gums and a tongue. All of it is
procedural Gamut geometry built from tables of human dental anatomy; nothing is taken from MHR,
MetaHuman or Humanoit's meshes.

- **Parts.** After the eye parts: `mouth_bag` (the oral cavity that closes the skin's mouth
  opening), `teeth_upper`, `teeth_lower`, `gum_upper`, `gum_lower` and `tongue`. The GLB names them
  `_MouthBag`, `_TeethUpper` and so on.
- **Teeth.** 28 teeth (incisors, canines, premolars, first and second molars) with standard crown
  widths, heights and depths, placed along upper and lower arch curves with about 2 mm of overbite
  and overjet and a curve of Spee. The upper set and its gum are skinned to `Head`; the lower set,
  its gum and the tongue to `Jaw`. The set is scaled by the eye spacing and the mouth width
  (0.8 to 1.25).
- **Lips and cheeks.** The lips, cheeks and the cavity are pushed 2.4 mm clear of the arches at
  rest and in every expression. For the `jaw*` expressions the lower set follows the jaw's rigid
  motion, fitted to the skin over the mandible (jawOpen drops the lower incisors about 3 cm).
- **Counts.** 29,528 vertices and 56,748 triangles.

### Pinned measurements

`mimic::solve` takes measurements in centimetres and finds the
identity and proportions that hit them, staying as close as possible to the start body so the
measurements you did not pin follow naturally:

```cpp
const mimic::Constraint pins[] = {{mimic::Measure::Height, 182}, {mimic::Measure::Waist, 80},
                                  {mimic::Measure::ArmLength, 60}};
const mimic::SolveResult r = mimic::solve(pins);   // r.params, r.achieved, r.worst_error_cm
```

The 14 measures are `anatomy::Measurements::rows()` in order. The solver is a minimum-norm
Gauss-Newton on whitened variables (20 body and 5 hand identity components within ±3σ, plus 9
symmetric proportion groups, plus a local girth for each limb tape and the neck, free only when that
tape is pinned). It starts from the mean body's Jacobian (computed once), refines it with Broyden
updates, falls back to a fresh forward-difference Jacobian when a step stalls, and holds a variable at
its limit out of the step rather than letting a clamp cancel it. Steps are accepted when the sum of
squared residuals falls. While iterating it measures only the pinned rows, on MIMIC's exact weld;
`achieved` is a full `measure()` of the result. A pinned height is met exactly through `height_cm`.
On Release builds with 2 cores, typical solves of 2 to 4 pins take 8 to 20 ms, and a drag step
(re-solving from the previous answer) takes at most 18 ms. Seven pins far from the mean take about
0.18 s. The first call takes about 0.5 s more to load the model and its mean Jacobian.

From the command line:

```sh
gamut body --model mimic --identity body00=1,head02=-1 --proportion uparms=0.3,r_hands=0.1 \
           --height 181 --expression smile --out hero.glb --measure -
gamut body --model mimic --slider frame=0.4,waist=-3,calf=2,index_length=0.3 --out a.glb
gamut body --model mimic --preset athletic_female --seed 7 --spread 0.5 --save-design me.gbody --out b.glb
gamut body --params me.gbody --out c.glb   # "model mimic" in the file selects MIMIC
gamut body nova.gbody --pose custom --out nova.glb   # with the file's clothes, hair and pose (ADR-2415)
gamut body --model mimic --list      # identity names, proportions, girths, sliders, presets, poses, expressions
```

A design file's look lines are part of the character: `gamut body` grows its hair and beard, dresses its `wear` lines, adds its accessories and makeup, and bakes the skin at its `look.textures` size, as the Character Creator shows it. `--textures`, `--look`, `--hair`, `--hair-color` and `--beard` override the file's values; `--random-look` and `--heritage` replace its skin and hair but keep its clothes and pose. When the file has `pose` / `pose.turn` / `pose.reach` lines, the GLB gains a constant clip with that pose (`Pose_Custom`, renamed with `--pose-clip NAME`; none with `--no-poses`), and `--pose custom` also writes it into the joint nodes as the shown pose. `--no-look` ignores every look line and gives the bare body, as before ADR-2415.

`body.model` is `Model::Mimic` and `body.model_scale` records the height scale that was applied.
`mimic::facs(body)` returns the raw 72 FACS shapes and `mimic::arkit_recipe("jawOpen")` gives the
FACS mix behind one ARKit shape.

## Materials

`mimic::bake_materials(body, look, options)` paints the skin and eyes for a body and
binds the maps to its parts; `write_glb` then embeds them as PNGs.

Whether or not maps are baked, `write_glb` gives MIMIC materials glTF extension profiles:
`KHR_materials_diffuse_transmission` (subsurface light) on the skin, sclera, caruncle, mouth
cavity, gums, tongue and teeth, and `KHR_materials_clearcoat` (a wet film) on the sclera, cornea,
tear line, caruncle and mouth parts. They are listed as used, not required, so other viewers show
the base material. The review tool (`tools/anatomy/review/mimic_look.cpp`) draws skin scattering as a screen-space blur with d'Eon and Luebke's six-Gaussian skin profile; since ADR-1552 each blur tap carries the exact integral of every Gaussian over its interval, so the narrow near-surface lobes keep fine detail sharp and only the red light spreads wide. The eye occlusion is three dark translucent parts,
`eye_occlusion`, `eye_occlusion_mid` and `eye_occlusion_outer`, after the caruncle. Since ADR-1532
the bands reach 4.6 mm onto the eye under the upper lid (half that under the lower lid, and 45 %
wider in the canthi) at alphas 0.66, 0.40 and 0.17, and lie 0.12 mm clear of the eye so the
corneal bulge does not hide them over the iris.

```cpp
mimic::SkinLook look;      // tone 0 light .. 1 deep, warmth 0 rose .. 1 gold, flush, freckles, stubble,
look.tone = 0.6f;          // brows, pores, hair_color, iris_color, seed
mimic::BakeOptions sizes;  // skin_size 2048, eye_size 512 (powers of two)
mimic::bake_materials(body, look, sizes);
```

From the command line: `gamut body --model mimic --textures 2048 --look tone=0.6,freckles=0.3,stubble=0.5`.
The skin bake paints regional undertones (yellower forehead, redder cheeks, nose and ears with
small capillary spots, a darker orbit), a lighter vermilion border on the lips, and with `stubble`
a beard shadow (blue-grey cast and shaved follicles on jaw, chin, upper lip and sideburns).
Skin maps are base colour (sRGB), tangent-space normal and ORM (occlusion, roughness, metalness 0).
All of it is generated from 3D noise and landmarks found on the body; no image data ships. At
2048² the face has about 0.4 mm per texel, so pores fade out; use 4096² for close-ups (about 9 s
on a 2-core machine). Review with `tools/anatomy/review/mimic_look.cpp`.

Skin microstructure is regional (ADR-1510): visible pores sit about 1 mm apart on the cheeks and
forehead, 0.6 mm on the nose and beside it and 0.7 mm (smaller and shallower) under the eyes, with
large sebaceous pores on the nose, the medial cheeks, the central forehead and the chin; a skin-line
network runs between them, the lips have vertical furrows instead of pores, and the colour carries
faint melanin speckle, a few small macules and a pinker alar crease. Vellus density is written to
the ORM alpha as 1 − fuzz and exported as `KHR_materials_sheen` on the skin. Only the large pores
survive at 2048². Since ADR-1544 the face also carries what a 2048² atlas can hold: a soft
surface texture 1-3 mm across (the "orange peel" that breaks up the highlight), pigment and blood
mottling at 4-15 mm (about ±7 % brightness and ±6 % redness), and roughness that varies in patches
around 0.55 on the face and 0.45 on the T-zone, so the skin no longer reads as polished wax.
Since ADR-1567 the face's microrelief is cellular, as scanned skin is. Domain-warped primary
furrows divide it into slightly domed plateaus about 0.9 mm across (0.55 mm on the lids), with
finer secondary furrows inside them, and funnel-shaped pores lie on their own irregular grid. The
face's normal map is differenced over half a texel, so 0.1 mm features keep their slope (the cheek
tilts about 5.5°, against 2° before). Pores and furrows darken the colour by up to 12 % and raise
the roughness and specular occlusion in the ORM map. Since ADR-1572 each plateau's dome has its own height, most of them low, so the highlight breaks
on a few plateaus rather than a regular field of bumps.

The nostrils are real cavities (ADR-1511, ADR-1528): the template is refined around each nostril
and a teardrop naris carved into the nasal base at load, so every identity and expression keeps
them. Each opening is placed from the nose's landmarks, 6.5 mm out from the midline and 9.5 mm
behind the tip, between the columella and the alar rim (about 10 x 5 mm, rounded behind and
narrowing toward the tip), and rises up to 6.5 mm into the vestibule. Since ADR-1562 the opening is shallow toward the tip (30 % of the depth at its front end), and the whole nasal base, 15 mm round each naris, is smoothed (volume-preserving Taubin rounds), so the alar rims and columella are rounded rather than faceted and from the front the openings read as thin shadows, not notches. The bake's vestibule tint is 60 % and the rim shade half of what ADR-1534 set. The skin bake darkens the
vestibule (redder, poreless, its ambient occlusion falling to under a tenth at depth), so the
openings read as dark from below and from the side. The review renderer also shadows direct light
in deep cavities from the baked occlusion (`micro=0` turns it off). The rim and the skin up to 1.8 radii around each opening (the sill toward the lip, the soft
triangle toward the tip) take up to 60 % less ambient light and a slightly darker, redder colour
(ADR-1534), since the shadow maps cannot resolve the nose's 3 mm overhang there.

### Limb muscles

Arms and legs carry muscle bellies and the grooves between them: the deltoid's three heads, biceps,
brachialis and triceps, the forearm extensors and flexors, the quadriceps, sartorius line, IT band,
hamstrings and adductors, and the calf's gastrocnemius heads, soleus and tibialis. They are placed
around bones from the body's joints and gated by skin weights. `SkinDetail::muscle` (`detail.muscle`,
-1..1) sets the definition; the Muscle slider drives it, and torso fat fades it. The back carries the
trapezius, infraspinatus, teres major and latissimus dorsi as landmarks.

### Skin age

`SkinLook::age` (`look.age`, 0..1, `age=` in `mimic_look`) ages the skin maps: 0 is a young adult
(the bake is unchanged), 1 about 75. The bake composes the body's own expression wrinkle maps
 into the base normal map at fixed fractions (forehead about half, crow's feet 0.65, smile
lines 0.55, frown and lip lines 0.4), raises crease strength by up to 60 %, coarsens pores and fine
lines, darkens under the eyes, adds solar lentigines on the face and the backs of the hands and makes
the colour slightly sallower and more mottled. Shape does not change: there are no jowls, eye bags,
thinner lips or loose neck skin. Comparison: docs/images/mimic/skin_age_2026-12-24.jpg.

### Creases, veins and moles

The skin bake also carries the body's fine detail: palm lines and the fine palmar crease network,
finger, wrist, inner-elbow, knee and ankle creases, loose wrinkles over the knuckles, elbow and
knee, two neck lines, veins on the back of the hand, inner forearm, elbow and top of the foot, and
moles. They are placed from the body's joints and gated by skin weights, so they follow proportions
and never paint across limbs. `SkinLook::creases` (0..2) scales their depth and `SkinLook::moles`
(0..3) the mole density; 0 for both gives the plain skin.

### Wrinkle maps

`mimic::bake_wrinkles(body)` (or `BakeOptions::wrinkles = true`) adds expression wrinkles as
animated maps: `SkinNormalWM1..3` and `SkinColorCM1..3` (the skin maps with
wrinkle set 1, 2 or 3 in) and sixteen region masks in `WrinkleMask0..3`, listed in `Body::wrinkles`.
The lines are placed from this body's own expression shapes (where and which way the skin
compresses), so they follow identity and face shapes. Per frame, a renderer turns ARKit weights into
region weights with `mimic::wrinkle_weights` and blends
`lerp(lerp(lerp(base, WM1, f1), WM2, f2), WM3, f3)`; `mimic::compose_wrinkles` does it on the CPU.
The GLB lists the textures and regions in the skin material's `extras.gamut_wrinkles`.
Gamut's importer reads them, and the renderer blends the maps on the GPU every frame from the
face's morph weights: a built-in surface shader on the skin takes the sixteen region
weights (`assets::wrinkle_shader_params`) and samples WM, CM and the masks from three texture
arrays. Faces at rest cost four mask fetches; OpenGL ES and crowds draw without wrinkles.

```cpp
mimic::bake_materials(body, look, sizes);
mimic::bake_wrinkles(body, {.depth = 1.0f, .seed = 1});
std::vector<float> w(anatomy::expression_names().size()); // ARKit weights, e.g. browInnerUp = 1
Texture normal, color;
mimic::compose_wrinkles(body, mimic::wrinkle_weights(w), normal, &color);
```

Review: `mimic_look out.ppm wrinkles=1 expr=browInnerUp:1`.



## Hair

`mimic::add_hair(body, options)` grows hair cards on the body's own scalp. Call it after
`generate` and before `bake_materials` and `build_lods`:

```cpp
Body b = mimic::generate(design.resolve());
mimic::HairOptions hair;
hair.style = mimic::HairStyle::Bob; // Crop, SidePart (default), Bob, Long
hair.length_scale = 1.0f;           // 0.3 .. 2
hair.color = {0.09f, 0.06f, 0.045f};
mimic::add_hair(b, hair);           // appends "hair_scalp" and the "HairCards" atlas
mimic::bake_materials(b, look);     // keeps the atlas, tints the scalp under the hair
mimic::build_lods(b);               // fewer rows and cards per level
```

The hairline is measured per body (forehead height, ear position), so it fits any identity;
`mimic::scalp_mask(b)` returns the per-vertex coverage. Since ADR-1540 the bake and the card roots evaluate the hairline at the exact point rather than
interpolating it over the skull's 15 mm triangles, the ear is measured from its own dense mesh, the
hairline wraps the ear down to the mastoid and the nape, and card roots stay about 12 mm clear of the
ear. Strands are grown in three layers through a
distance field of the body, pushed clear of the skin and laid as tapered, double-sided cards with an
alpha-mask material (glTF `alphaMode` MASK, cutoff 0.35). Since ADR-0637 roots near a parting start
at the line (a 2 mm scalp line, not a strip), card normals lean toward the head's shell so the cards
shade as one mass, and short cards end in the atlas's staggered tips. Review renders:
`mimic_look out.ppm hair=bob hair_rgb=0.2,0.12,0.06`. From the command line:
`gamut body out.glb --model mimic --hair bob --hair-color 0.2,0.12,0.06 --textures 2048 --lods`.

Since ADR-0638 the groom is parametric. `HairOptions::style` takes twelve styles (`Crop`,
`SidePart`, `Bob`, `Long`, `Buzz`, `SlickBack`, `Curly`, `Afro`, `Wavy`, `Ponytail`, `Pixie` or
`None`) and `HairOptions::shape` (a `HairShape`, also `Look::hair`) adjusts any of them with 20
controls (24 in all since ADR-2650) listed by `mimic::hair_controls()`: length per region (`top`, `fringe`, `sides`, `back`,
`fade`), combing (`part`, `sweep`, `volume`, `gravity`, and `frame` to bring side hair forward round the face), texture (`curl`, `curl_size`,
`frizz`, `width`), hairline (`hairline`, `recession`, `crown`) and colour (`grey`, `roots`, `tips`).
A negative `sweep` combs forward into bangs cut above the eyes. In `.gbody` files they are
`hair.<control> value`.

Tied hair (ADR-2650): `tie_height` moves a `Ponytail` tie from the nape (-1) through above the
occiput (0) to high on the crown (1); `tie_part` (0..1) parts the top at `part` and sweeps it out
to the sides before it is gathered, instead of combing it straight back; `loose` (0..1) leaves a
share of the temple and sideburn locks hanging free beside the cheeks. The tail stands off the
skull by 20 mm + 15 mm x `volume`, ramped in over the 40 mm after the tie, and its bunch radius is
9 mm + 11 mm x `volume`, so the default ponytail no longer lies flat down the back of the head.
The reference-sheet look is `groom=tie_height:0.8,tie_part:1,loose:1,volume:0.5,wisp:0.6`. The
controls only act on tied styles; every other style is unchanged.

Facial hair: `mimic::add_beard(body, {.style = mimic::BeardStyle::Full})` grows a moustache, goatee,
chin strap, short, full or long beard (`BeardShape`: `length`, `density`, `moustache`, `cheeks`,
`neck`, `curl`, `width`, `grey`; `mimic::beard_controls()`), appended as part "hair_beard". Each card
moves rigidly with its root triangle, so the beard follows the jaw and mouth expressions. In a Look:
`beard.style full` and `beard.<control> value`. Review renders:
`mimic_look out.ppm hair=bob groom=sweep:-1,fringe:0.6 beard=full bgroom=length:0.4`.

Face and tongue joints: `gamut body --model mimic --face-joints` adds the 52 face joints of
ADR-1122 (brows, lids, cheeks, nose, lips, chin, jaw line) and a four-joint tongue chain,
TongueRoot > Tongue1 > Tongue2 > TongueTip under Jaw, so faces and speech can be posed
with bones as well as with the FACS shapes. The rest pose is unchanged. Bodies carry up to eight
skin influences per vertex; the GLB writes the second four as `JOINTS_1`/`WEIGHTS_1`.
Add `--face-detail` for 27 more face joints (a second lip ring, inner lip corners, cheekbones,
temples, nose wings, lid creases, under-eyes, philtrum, chin tip, jaw angles): 79 face
joints, 143 joints in the body, and the ARKit joint fit captures 62 % of the shapes' motion
instead of 56 %. The tongue chain joins that fit, so `tongueOut` is a bone pose.

Strand hair: the cards above are for real-time LODs. For the engine's strand groom,
`groom::mimic_groom(body, hair)` and `groom::mimic_face_groom(body)` build the
same hairstyle, brows, lashes and beard as simulated strands. From the command line,
`gamut body out.glb --model mimic --hair afro --beard short --groom out.vgroom` writes them as one
`.vgroom` (`--groom-density` sets the scalp strands per cm², 150 by default).

### Nose

The template's nose is registered onto GNM's mean nose when the asset is built (ADR-2635): a
similarity fit on the outer nose, then a non-rigid fit over a 28 mm zone that fades into the
cheeks and lip. The residual is 0.047 mm mean and 0.309 mm max; `mimic::nose_report()` returns it.
Face shapes and identity still move the nose as before.

![MIMIC's nose before (top) and after (middle) registration onto GNM's mean nose (bottom)](images/mimic/nose_gnm_graft.jpg)

## Live expressions

`ExpressionEvaluator ev(body, shapes); ev.evaluate(weights);` is the per-frame path for
captured faces, lip sync and previews. It evaluates all 52 ARKit channels in about 0.9 ms on one
core, or 0.5 ms with `ev.evaluate(weights, &job_system)`. Results are within 2 µm of
`apply_expressions`, and `ev.touched()` lists the vertices that can change.

The Character Creator's preview uses the same path with `animation::ExpressionPerformer` and
`GazePerformer` (Alive, ADR-2634): the eyes follow the pointer, look at the camera during a slider
drag, and the head, neck and chest turn through `anatomy::add_turns`.

### Face rig contract

What the engine's face layers (Expression, Eyes, LipSync;..0364) and any other driver
can rely on, for every MIMIC body:

| Part | Contract |
|---|---|
| Morph targets | The 52 ARKit names of `anatomy::expression_names()` on the skin mesh (GLB `extras.targetNames`), ARKit spelling: `eyeBlinkLeft`, `mouthSmileRight`, `jawOpen`, `tongueOut`. Left means the character's left (+X). Pose correctives follow as `corrective_<pose>`, unless the GLB carries the run-time network. |
| Range and neutral | Weights 0..1; 0 is the neutral face. Shapes add linearly (`apply_expressions`, `ExpressionEvaluator`). |
| Joints | `Head`, `Neck`, `Jaw`, `Eye.L`, `Eye.R` of the 60-joint starter layout. The body faces +Z with +Y up; joint rest rotations are the starter layout's. |
| Gaze | Turn `Eye.L` / `Eye.R`: the sclera, iris, pupil and cornea are skinned to them. `eyeLook*` shapes also turn the eyeball and add lid follow; use one or the other, not both. |
| Jaw | `jawOpen` lowers the jaw, lower teeth, gums and tongue inside the shape. Do not also rotate `Jaw`: set `LipSyncComponent::jaw_bone` to `""` on MIMIC characters. |
| Lids and mouth | Morph weights only. |

What each layer drives on MIMIC (`gamut_mimic_face_rig_tests`):

- Expression: every channel. `nasolabialDeepen` and `mouthPlatysma` have no ARKit shape, so on a
  face without targets of those names they drive ARKit shapes instead: nasolabial as
  0.5 `cheekSquint`, 0.35 `mouthUpperUp` and 0.15 `noseSneer`, platysma as 0.6 `mouthStretch`,
  0.4 `mouthLowerDown` and 0.3 `mouthFrown`, per side. Change the emotion with `set_emotion`.
- Eyes: `eyeBlink*` and `eyeWide*`, and the eye, head and neck joints. With
  `EyesComponent::look_shapes` it aims the eyes through `eyeLook*` instead and leaves
  the eye joints at rest, so MIMIC's sculpted lid follow moves with a gaze it drives: each eye's
  pitch over `look_up_degrees` (22) or `look_down_degrees` (25) and yaw over `look_side_degrees`
  (28, out for the eye on the side it turns to, in for the other) become the weights, and the
  generic `lids_follow` droop is off. Use it on MIMIC characters.
- LipSync: `jawOpen`, `mouthClose`, `mouthFunnel`, `mouthPucker`, both rolls, `tongueOut` and
  the sided smile, stretch, upper-up, lower-down and press shapes (the ARKit `Left`/`Right`
  names now; before, only `_L`/`_R` names matched and these ten stayed at 0).

## Soft tissue

`tissue::Simulator sim(body, tissue::default_profile());` (`gamut/anatomy/tissue.hpp`)
adds secondary motion after skinning: call `sim.step(dt, positions, normals)` each frame with the
skinned vertices and it adds a small, damped lag to belly, hips, chest, thighs, calves, upper arms
and jowls (3 to 12 mm in the conservative default). A few dozen springs are spread smoothly over
the skin, run at a fixed rate (the same result at 30 or 144 fps), reset on teleports, and cost about
0.05 ms per character. Profiles are text (`tissue::to_text` / `parse_profile`): regions name joints,
tissue depth, frequency, damping, inertia, gravity sag, maximum offset and handle count, so creatures and
stylised characters can opt in to different motion. `set_quality(Off/Low/Medium/High)` and
`set_significance(0..1)` scale or fade it per character.

Regions can be limited and switched. `mask belly` in a region multiplies its coverage by a
named per-vertex mask passed to `Simulator(body, profile, masks)`. Masks are text (`tissue::to_text` /
`parse_mask`) or built with `tissue::sphere_mask(body, name, centre, radius, feather)`. A region whose
mask is missing binds nothing (`stats().missing_masks`). `enabled 0` ships a region off for opt-in, and
`sim.set_region_enabled("abdomen", true)` fades it in or out over about 0.25 s.

Distance and budgets: pass the character's projected height each frame,
`sim.set_view_pixels(tissue::projected_pixels(1.8f, distance, fov, viewport_h))`. The profile's
`view_pixels 60 240` fades the response below 240 px and stops simulating under 60 px, restarting only
above 69 px. `budget_frames 30` turns `budget_ms` into a hard limit: after 30 steps over it the character
fades out (`stats().budget_off`) until `reset_budget()` or `set_quality()`.

Review scenes: `tools/anatomy/review/mimic_tissue.cpp OUT_DIR [seed=N]` runs rest, walk, a dead
reversal, a jump and a head shake with jaw chatter under off, conservative and lively profiles. On the mean
body, the conservative profile peaks at 11-12 mm at stops and landings (the cap) and settles in about
0.3 s, the face moves 1.3 mm, and a step costs 0.2-0.35 ms. Rows are scenes and columns are profiles:




Tissue does not sink into the rest of the body. A profile names colliders, joint chains
whose skinned skin is sampled each step, and each region lists the colliders it may touch:

```
collider thigh_l
  bone LeftUpperLeg LeftLowerLeg
  radius_scale 1
end
region thigh_r
  ...
  collide thigh_l
end
```

The default profile keeps belly, hips and chest off the arms and thighs and the thighs and calves
off each other; contacts flatten into a soft patch. `sim.stats()` reports colliders and contacts.

## Captured motion

`gamut::anatomy::capture` (`gamut/anatomy/capture.hpp`) puts recorded performances on
any generated body:

```cpp
#include "gamut/anatomy/capture.hpp"
auto bvh = capture::parse_bvh(text);           // RGB MoCap, Mixamo, Rokoko, SMPL, Unreal names
capture::RetargetReport report;
capture::Clip clip = capture::retarget(body, *bvh.bvh, {.fps = 30}, &report);
auto face = capture::parse_face(csv);          // Live Link Face CSV or RGB MoCap face TXT
capture::add_face(clip, *face.track);
clip.name = "Take1";
auto glb = write_glb(body, "Hero", {}, color, true, {}, true, {}, std::span(&clip, 1));
```

Joints match by name (namespaces and `mixamorig` prefixes are ignored). The source's rest pose is
its BVH offsets, so a T-pose file lands on MIMIC's A-pose without any pose matching; the root's
travel scales by leg length and the feet are grounded (`ground`, `in_place`, `yaw_degrees`,
`unit_scale` change that). The face track drives the 52 ARKit shapes MIMIC already makes. From the
command line:

```
gamut body hero.glb --model mimic --mocap take.bvh --face take.csv --clip-name Take1 --mocap-fps 30
```

RGB MoCap (a free Blender add-on that turns one video into a BVH and a face track) is the
cheapest way to get both files; its BVH and Live Link CSV or TXT face export load unchanged.

FBX takes (Mixamo, Rokoko, Blender, Maya, MotionBuilder) load the same way:
`capture::parse_fbx(bytes, {.take = "Take 001"})` returns a `Bvh` whose rest pose is the file's
static pose, in metres with +Y up, so `retarget()` and its options apply unchanged. On the command
line `--mocap take.fbx` picks the first animated take, or the one named by `--mocap-take`.

Captured feet slide: the actor's proportions differ from the body's and retargeting turns joints
only. `capture::fix_foot_contacts(body, clip)` finds the frames where each foot is
planted (ankle within 4 cm of its lowest point in the clip and slower than 0.3 m/s, with 1.5×
hysteresis before it lifts) and pins the ankle there with two-bone leg IK, easing in and out over
0.1 s and lowering the hips where a pin is out of reach. Only the hips height and the thigh, shin and
foot rotations change; each foot keeps its animated world rotation. `detect_foot_contacts` returns
the spans without changing the clip. On the command line add `--mocap-feet`:

```
gamut body hero.glb --model mimic --mocap take.bvh --mocap-feet
```

It prints how many contacts it pinned, the largest slide before and after, and how far it lowered
the hips.

The balls of the feet are pinned too (`ContactOptions::toes`, on by default):
`detect_toe_contacts` finds the spans where each `Toe` joint is planted, with the same thresholds
measured against its own lowest height, and while one is planted the ankle is aimed where the
ball stays on its pin. A flat foot is held either way; at heel-off the ankle's contact ends but the
ball's goes on, so the foot pivots about the ball instead of sliding or, with the ankle pinned
through the blend, pushing the ball into the floor. A second line reports the toe contacts and
their slide.

For `root_motion` states, split the travel off the hips with
`capture::extract_root_motion(body, clip)`. It puts a trajectory on the floor under the
hips (their path at y = 0 and their heading, smoothed over 0.3 s, with the first and last frames
exactly under the hips) and leaves the sway and pelvis twist on the hips, so the world pose of every
joint is unchanged. The GLB writes the trajectory on the character's root node, the parent of
`Hips`, which is the root node a controller uses when it names none:

```
gamut body hero.glb --model mimic --mocap take.bvh --mocap-feet --mocap-root
```

```json
{ "states": [ { "name": "walk", "clip": "Capture_1", "root_motion": true } ] }
```

It prints the trajectory's length, its start-to-end distance and turn, and the largest hips sway
left relative to it. `--in-place` (which removes the travel) and `--mocap-root` exclude each other.
`bake_root_motion` folds the trajectory back into the hips.

### Live face capture

Live Link Face on an iPhone streams one UDP packet per tracked frame (port 11111 by default).
`capture::LiveFaceReceiver` listens for them and `capture::LiveFaceRecorder` turns them into the
same `FaceTrack` a CSV file gives, so a live take plays on a clip through `add_face`:

```cpp
using namespace gamut::anatomy::capture;
std::string error;
auto rx = LiveFaceReceiver::open({.port = kLiveLinkFacePort}, &error);
LiveFaceRecorder rec;
std::vector<LiveFaceFrame> frames;
// each frame of the app loop:
frames.clear();
rx->poll(frames);
for (const LiveFaceFrame& f : frames) rec.add(f); // f.weights is in expression_names() order
// when the take ends:
add_face(clip, rec.track());
const std::string csv = rec.csv(); // Live Link Face CSV; parse_face reads it back
```

From the command line, record a take and put it on a body:

```
gamut face-listen --seconds 30 --smooth --out take.csv
gamut body hero.glb --model mimic --mocap walk.bvh --face take.csv
```

`face-listen` prints a status line every second (frames, subject, dropped frames, bad packets
and the current `jawOpen`); `--subject` picks one phone when several stream to the same port,
`--frames N` stops after N recorded frames.

In the Studio, select the character and open the Face panel's Live face section. Pick the port
and press Connect Live Link Face. While editing, it runs through the face preview, so
nothing is saved; during Play it drives the running character. The panel shows the packets
received, the subject and how many blend shapes the stream drives.

In the app, add the computer's address as a Live Link target and point it at the port. Only
packet version 6 is read; other versions are reported in `last_error()` and dropped. Frames from a
second phone are ignored unless `subject_filter` names it, and frames that arrive out of order are
dropped. The head and eye rotations (`rotations`, 9 values) are recorded and written to the CSV
but not applied to the head or eye joints yet.

Phone tracking jitters a little while the face is still. `capture::LiveFaceSmoother` filters
each frame in place before it is shown or recorded, and `capture::smooth_face(track)` does the
same to a recorded track. Both use the One Euro filter, whose cutoff rises with speed:
on a test channel with sensor noise it removes about three quarters of the jitter at rest and
keeps 96 % of a blink's height, two frames behind at 60 fps. Lower `min_cutoff` for a calmer
face, raise `beta` if fast moves look late.

## LODs

`mimic::build_lods(body)` adds four levels to `body.lods`: index lists over the same
vertices (skin, UVs and expressions are shared), one range per part. `write_glb` then exports them
as the optional `MSFT_lod` extension with suggested screen coverage; from the command line,
`gamut body --model mimic --lods`. Review one level with `mimic_look lod=N`.

| Level | Triangles | Max error | Head error | Use below screen height |
|---|---|---|---|---|
| LOD0 | 68,096 | - | - | - |
| LOD1 | 34,880 | 1.16 mm | 0.49 mm | 50 % |
| LOD2 | 19,342 | 2.96 mm | 1.35 mm | 30 % |
| LOD3 | 7,766 | 7.95 mm | 3.24 mm | 15 % (no lashes, brows, tear line) |
| LOD4 | 3,196 | 19.7 mm | 8.8 mm | 7 % (no cornea, teeth, gums, tongue) |

The errors above are at rest. The levels share LOD 0's morph targets, so a shape can stretch a
collapsed edge: on a rest-only bake, LOD1 reaches 4.7 mm in `tongueOut`. Pass the expressions to keep
LOD 1-3 within their error in every shape; `gamut body --lods` does this:

```cpp
const auto shapes = expressions(body);
mimic::LodOptions options;
options.shapes = shapes;
mimic::build_lods(body, options);
auto worst = mimic::lod_expression_errors(body, shapes, 0); // per shape, metres
```

The worst expression error is then 0.81 mm at LOD1, 1.89 mm at LOD2 and 4.54 mm at LOD3, with the same
triangle counts.

The Character Creator's Save with "Baked LODs" passes the expressions the same way.

Each level node in the GLB carries its measured `max_error` in metres as `extras.gamut_lod_error`.
Gamut's glTF importer reads `MSFT_lod`. A level whose primitives reuse LOD 0's
`POSITION` accessors, as MIMIC's do, becomes LOD 0's own `MeshLod` list (that primitive's indices
in each level), and the level is not imported as a mesh. The renderer then switches at the measured
error rather than at levels the importer simplified itself. Files from other tools without
`gamut_lod_error` get an error from `MSFT_screencoverage`: the error that spans one pixel at that
coverage of a 1080-pixel screen. Levels with their own vertices import as before, as separate
meshes.

Building takes about 2 s on a 2-core machine, so it is opt-in. Gamut's importer does not read
`MSFT_lod` yet and builds its own LODs for imported files.

## Baking the asset

The runtime never reads MHR files; only the bake does. To rebuild the asset:

```sh
gh release download v1.2.2 -R facebookresearch/MHR -p "mhr-assets-v1-common.zip" -p "mhr-assets-v1-lod1.zip" -D mhr
(cd mhr && unzip -o mhr-assets-v1-common.zip && unzip -o mhr-assets-v1-lod1.zip)
python3 tools/anatomy/bake_mimic.py --assets mhr            # needs NumPy only
```

The bake checks both `.npz` inputs against pinned SHA-256 digests and is deterministic: the
committed asset has SHA-256 `471f6dad0ab3a16bfd7959f86112834a4e0c461baf782743d924fac243624a92`
and a rebuild must reproduce it byte for byte. `--report` prints joints and shape statistics.

The Lower belly slider (`Params::belly`, -1..1) pulls the front midline between the pubis
and the lower ribs back towards the chord between them (negative) or adds a forward belly of up to
3 cm (positive), fading off at the flanks; the slim, athletic and average female presets use -0.7,
-0.8 and -0.5. It is saved as `belly` in `.gbody`.

Hair grows under `HairOptions::down`, which defaults to straight down. A body shown in one fixed pose can grow its hair under the posed head's down (world down in the head's rest frame), so it hangs straight once posed. `generate(design, look, textures, hair_down)` takes a callback that sees the bare body.

Head size (`Params::head_size`, -1..1, `.gbody` `head_size`) scales the head about the
Head joint by 0.85 to 1.15 times, with its eyes, mouth, lashes, brows and expressions, blended down
the neck by the skin weights; hair, beard and accessories are fitted after it. `Body::head_scale`
records the factor. Stylised characters (+1) have larger heads than MHR's scans. The body grows
taller by the crown's rise, unless `head_size_in_height` (`.gbody` `head_size_in_height 1`, set by
the feminine face character) says a pinned `height` already includes it (ADR-2651).

Cleavage (`detail.cleavage`, -1..1) moves each breast mound towards the midline and up, the
shape a push-up top gives, or sets the mounds apart; the sternum does not move.

Bust height (`detail.bust_height`, -1..1) moves the whole breast with its fold up to 2.5 cm higher
or lower, fading towards the sternum and under the arms.

Buttocks (`detail.glutes`, -1..1): every body's cheeks are rounded medially so they meet in
a narrow intergluteal cleft, and their underside rounds into the gluteal fold over a slight undercut
of the thigh (18 mm peak on the feminine form, 12 mm on the masculine one). The control scales the
projection 0.4 to 1.6 times; skin in front of the Hips joint does not move.

Pose presets are fitted to each body with `anatomy::pose(body, id)`: an arm that hangs
beside the body (relaxed, contrapposto, stride, the free arm in reach) opens just enough, at most 20°
per side, for the forearm and hand to clear the hips and thighs by 4 mm, so wide-hipped and full
bodies keep their hands at their sides instead of in them. `pose(joints, id)` is the unfitted preset.
The GLB pose clips and correctives, the Character Creator preview, `mimic_inspect` and `mimic_look`
(`posefit=0` turns it off) use the fitted form.

Pose correctives are a second asset from the same inputs:

```sh
python3 tools/anatomy/bake_mimic_correctives.py --assets mhr   # about 30 s, NumPy only
```

It reuses `bake_mimic.py` (and so its digest checks), verifies its joint mapping against MHR's
forward kinematics, and writes `engine/anatomy/data/mimic_correctives.bin` (SHA-256
`8fd71e97b138c6c6f0377a5a24361124aca8ff3eac44f728f19c7900214f9198`, byte-for-byte reproducible).
`--fixture` prints the reference used by the C++ parity test.

The bake:

1. reposes MHR from its rest pose into the starter A-pose with linear blend skinning: the upper arm
   and forearm by bone direction and the clip elbow axis, the hand and fingers by the knuckle line
   (index base to pinky base) so the palm faces the thigh, the thumb by chained minimum rotations,
   the legs by the starter knee axis, the forearm twist joints blended from elbow to wrist;
2. remaps every MHR joint's skin weight onto its starter joint, keeps the 4 largest and quantises to
   8 bits;
3. fits each joint's regressor: minimum-norm affine weights over up to 192 vertices of the ring
   between the joint and its parent (eyes: vertices within 2.2 cm) that reproduce the rest joint
   exactly;
4. splits vertices at UV seams, converts centimetres to metres and stores the identity and
   expression shapes as sparse 16-bit deltas (deltas under 2 µm dropped);
5. differentiates MHR's skinning for each of the 68 proportion parameters (central differences,
   h = 1e-3) into linear vertex and joint bases, except the hand scales, which are stored as
   wrist-subtree weights plus a blend-band residual and applied exactly (format version 2).

## Run-time pose correctives

The default GLB corrects only the pose presets (one `corrective_<pose>` target each). With the
network stored, Gamut corrects every pose: clips, captured motion, IK and edited poses.

```sh
gamut body --model mimic --runtime-correctives --out hero.glb   # +5.9 MB
```

The Character Creator's Save stores it for every MIMIC character. The body mesh gets the
`GAMUT_pose_correctives` extension (the "GPCN" blob of `mimic::pose_network_blob`), and the preset
targets are left out. On import each body primitive maps its vertices to the network's welded
positions. Each frame the renderer evaluates the network once per character from the skin matrices
(about 1.2 ms on the CPU) and adds the offsets before skinning, re-uploading only when the pose changes.
It reproduces `mimic::pose_correctives` to 0.1 % (test: `MIMIC export: the pose-corrective network
round-trips ...`).

Garments follow the correctives too (ADR-1701). `mimic::dress` records in `Body::corrective_source`, for
every garment vertex, the skin vertex it was cut from, and both `mimic::pose_correctives` and the
network's vertex table give the garment vertex that skin vertex's offset, so a raised arm or a deep
bend does not push the corrected skin through the cloth.

![Winter outfit in the T pose with run-time correctives: garments without them (left) and following the skin (right)](images/mimic/garment_correctives_before_after.jpg)

Raised arms no longer pull spikes out of the armpit (ADR-1702). The fit's collision only pushes
fabric away from skin it lies on, never into the chest wall facing the inside of the arm, a layer is
pushed off the one beneath along its own normal, and around each armpit the garment's weights are
diffused over its own mesh, so the cloth bridging the crease deforms as one piece.

![T pose, winter and casual tops: before ADR-1702 (first and third) and after (second and fourth)](images/mimic/armpit_spikes_before_after.jpg)

### Reference-sheet outfit

The `summer` outfit preset (ADR-2631) is the benchmark outfit from the GAMUT reference sheet: briefs, white ankle socks, white laced sneakers, a `camisole` (level front edge, two spaghetti straps, a bow at the centre front) and a 28-pleat charcoal `tartan` skirt. Wear lines take `pleats N`, `pleat_depth`, `box`, `strap`, `bow`, `sole` and `laces`. Pleats are geometry on the skinned skirt and are not simulated, and the camisole hugs the torso more closely than the loose garment in the sheet.

### Skirts, dresses and robes

`wear skirt`, `wear dress` and `wear robe` (ADR-2430) hang below the hips. Their lower part is not cut
from the skin: it is a tube of rings round the convex hull of the hips, legs and whatever is worn under
it, so it closes the gap between the legs. `hem` places the hem as a fraction of the way from the hip
joint to the ankle (about 0.5 at the knee, 1 at the ankle) and `flare` widens it per metre of drop.
A dress adds a sleeveless bodice, a robe a long-sleeved one with a crossover V; `open` opens a robe's
front, and a `belt` worn with it goes over the robe and ties it closed.

```text
wear skirt hem 0.55 flare 0.2 color 0.1 0.1 0.15
wear dress length 1.3
wear robe open 0.06
wear belt width 0.05
```

The tube's front follows the thighs, so it lies over the lap when seated, its back stays mostly with
the pelvis, and the weights in between are smoothed over the tube so a stride opens the hem without
tearing it. The cloth stretches rather than folds: it is skinned, not simulated (see the limitations).

## Children

`age_years` (4 to 18; 0, the default, is an adult) makes the design the child it grew from (ADR-2490):

```text
age_years 9
```

or `gamut body --model mimic --preset average_female --age 9 --out girl.glb`. The skeleton and skin
are retargeted so head height and leg length over stature follow published paediatric references
(within 1 SD at 6, 9 and 12 on the presets), the stature is the design's adult height scaled by the
reference child-to-adult ratio, and the face takes a smaller nose and lower face, fuller cheeks and
near-adult eyes. Rigging, skin weights, expressions, LODs and the starter clips keep working.
Whatever the design says, a child has no genital, cleavage or breast detail and no breast or buttock
soft tissue, and is always dressed: with no outfit in its look it wears `casual`.
`mimic::age_proportions(body)` measures the ratios and `mimic::age_reference(age, masculine)` gives
the reference means and SDs. Review renders: `mimic_dump OUT a6=preset:average_female~age=6 ...`
(see `tools/anatomy/review/README.md`).

## Baked soft tissue

`--soft-tissue` gives the character jiggle joints and bakes its breast and buttock motion into
every clip it exports (ADR-1752), so any glTF player shows it without a simulator:

```sh
gamut body --model mimic --preset average_female --soft-tissue --out runner.glb
gamut body --model mimic --soft-tissue --physique amount=1.2,breast_firmness=-0.3,support=0.5 --out soft.glb
```

`tissue::rig_jiggle` adds `Breast.L`/`Breast.R` (children of `Chest`) and `Glute.L`/`Glute.R`
(children of `Hips`) at each mound's weighted centre, and hands them part of their parent's weight
by the region mask and its mobility, so the skinned body is unchanged at rest and in any pose while
the joints stay at rest. `tissue::bake_jiggle` runs the character's soft tissue (ADR-1751) on the clip
(cyclic clips are warmed up for at least 2.5 s so the loop starts settled) and fits each joint's
translation and small rotation per frame by least squares to the simulated vertex offsets. Clips
that leave the tissue still (the face clips) do not key the jiggle joints, and clips read from a
GLB key only the joints they animated, so face clips stay layers. `--physique` takes `amount`,
`breast_firmness`, `glute_firmness`, `body_firmness` and `support` (ADR-1751).

## Verification

### Anatomical foundation inspection

`tools/anatomy/review/mimic_inspect.cpp` renders every inspection view and writes a report on
geometry, topology, UVs, normals, weights, skeleton, symmetry and pose deformation;
`tools/anatomy/review/check_glb.py` re-imports the export and runs the Khronos glTF validator. The
results, images and open defect log are in MIMIC_FOUNDATION.

### Against Meta's own runtime

`tools/anatomy/verify_mimic_mhr.py` runs MHR's reference PyTorch code (`mhr._torch_rig`) on the
bake's repose transforms and compares it with the bake:

```sh
python3 -m venv /tmp/tv && /tmp/tv/bin/pip install numpy torch --index-url https://download.pytorch.org/whl/cpu
git clone https://github.com/facebookresearch/MHR mhr-src
/tmp/tv/bin/python tools/anatomy/verify_mimic_mhr.py --assets mhr --mhr-src mhr-src
```

Result on 2026-12-22 (MHR commit `eaa6b64d`, torch 2.16 CPU): the rest skeleton matches exactly
(rotation error 8e-16); the neutral body and 8 random identities within ±2.5σ reproduce to
0.0004 mm at worst. Proportions at their limits and at random values, with and without identities,
reproduce MHR to 0.19 mm at worst (joints exact); the tolerance is 0.5 mm. Pose correctives are excluded on both sides because they are not baked.

### Parity fixture

`tests/anatomy/mimic_tests.cpp` ("the C++ generator matches the float64 bake reference") checks
seven vertices, four joints and the height of one identity (`identity[0] = 1.5`, `[3] = -1`,
`[20] = 2`, `[41] = 1`) against values computed by the bake in float64 before int16 quantisation,
to 0.02 mm. Regenerate them with `bake_mimic.py --assets DIR --fixture`; the identity and indices
are `FIXTURE_*` in the bake script. A second fixture ("proportions match the float64 bake
reference") covers six proportions, including a finger segment and a hand scale.

### Unit tests

`gamut_anatomy_tests` (24 MIMIC cases): topology and names; the default body passes
`anatomy::validate` with a closed surface, is floored and has its eyes in the sockets; parity
fixture; exact height scaling, with every joint inside the mesh for random ±2σ identities; identity
components move the regions they name; the ARKit shapes move the right side and region and keep the
surface closed; every starter pose skins to finite positions, nothing more than 6 cm below the
floor and the hands within 8 cm of the forearm height; the GLB carries one primitive per part over 43,800 vertices, 52 morph targets on each, 60 joints and the
starter clips; the eyes are open and rigged, and the lids clear them at rest, in every expression and at 30° gaze (exact ray casts); the central lid margin rests within 2 mm of the eyeball and a blink closes the eye; proportions lengthen the bones they name, per finger and per side; extreme
proportions stay valid, closed and skinnable; tape measurements are plausible on the scan body;
pinned measurements solve within tolerance; measurement sliders hit their own tape with little leak;
local girths move only their limb; the bust projects two symmetric mounds and the arms stay put; length sliders lengthen what they name; body sliders at both
extremes stay valid; presets and seeded Generate are valid and reproducible; `.gbody` round-trips
every parameter; and generation and expressions stay inside their time budgets (skipped under
sanitizers). `ExpressionEvaluator` matches `apply_expressions` within 2 µm and drives all 52
channels in under 1 ms. Ten soft-tissue cases cover rest stability, collision, gravity sag, impulse and decay,
damping, frame-rate independence, determinism, teleports, seams, compression, identities, asymmetric
bodies, transitions, profiles, quality tiers, significance, budgets, masks, per-region enablement, the projected-size fade, an abrupt reversal and a jump landing. Six capture cases cover BVH and face-track import, retargeting
and animation export.

## Limits

- Soft tissue collides only with the character's own limbs and torso; it
  cannot undo penetration that skinning already creates (crossed legs), has no GPU path and no
  editor, CLI or GLB-bake hook yet.

- Eyelashes are lid-margin ribbons (160 per eye, double-sided, fixed dark colour), stuck into
  clumps of 3-7 whose tips converge onto the clump's middle lash, with the back row joining the
  front row's clumps and about one lash in sixteen a crossing stray (ADR-1532). Since ADR-1571 the
  upper rows start at the lacrimal punctum, the inner lashes are about 5 mm and stand upright, and
  the clumps are tighter. Since ADR-1580 the skin carries a dark upper lash line and the upper lashes
  are 0.17 mm at the root with less curl; the
  tear line and caruncle are simple geometry; no plica. The eye occlusion
  is three translucent bands; `bake_materials` gives them one fade texture so the shade falls
  continuously from the lid margin to nothing (ADR-1901), while an unbaked body still shows the steps.
- Lips are base x (0.76, 0.40, 0.46) at roughness 0.52, painted up to a border placed past each
  lip's measured crest (ADR-1900; still a painted height, not a measured colour edge); the large nose pores are shallow enough to read as
  texture, not dots. Closed lips can leave a hairline gap that shows the teeth (ADR-1610).
- Upper lashes leave 0.1 rad below the eyeball radial and curl 0.45 rad, so from the front they read as a
  short dense fringe; the strip between lid and globe is a dark matte shadow, but the millimetre gap itself
  remains (ADR-1602). The leading woman preset tapers the lower face with head components 6, 8 and 12 (ADR-1601).
- Brow hairs are 0.13 mm wide and matte (roughness 0.68) over a skin under-tone painted 85 % toward
  the hair colour, so at portrait distance they read as a solid band (ADR-1586); only one arched groom ships.
- Brows are 650 opaque strands each with a fixed shape and density; no brow styles yet. The eye-look shapes
  duplicate the eye joints, so drive one or the other. `tongueOut` on a closed jaw parts the
  lips around the tongue, vertically only.
- The mouth is checked at full expression weights. Lip shapes' cavity rows are also re-conformed over
  the open jaw, so `jawOpen` + a lip shape keeps the cavity out of the gums, except
  `jawOpen` + `mouthClose`, whose cavity edges still graze the gum fronts (5-6 triangles). Lip skin
  is not re-conformed in blends. Teeth have no wear, gaps or individual variation.
- Skin and eye textures are procedural (`mimic::bake_materials`); so are the teeth,
  gums, tongue and mouth cavity. The socket is a flat colour, and the brows are painted into the
  skin map. Lids are conformed to the eye at full expression weights, but
  blends of several expressions are not re-checked. Identities with a low lower lid (scleral show)
  keep up to about 3 mm between the lower lid and the eye, which shows more of the pink socket.
- `mouthClose` is approximated by MHR's lips-toward shape.
- Pose correctives reach arbitrary animation in Gamut only from GLBs that carry the network; run-time correction moves positions only (normals stay skinned), and groom roots, crowds and other glTF viewers do not see it.
- Scalp hair is alpha-masked cards in four styles: no strand rendering or hair dynamics, no curly, coily, braided or up styles, no helmet LOD. Hair is grown after the body, follows expressions but not correctives, and must be regrown when the identity changes (or carried onto the new body with `mimic::carry_hair`).
- Captured motion is read from BVH or FBX (FBX is sampled at the file's frame rate, so tangent detail between frames is lost), retargeted per joint with no IK, so feet can slide on very different proportions unless contact cleanup pins them (ankles and the balls of the feet; contacts from joint height and speed only); root motion extraction keeps the hips' raw heading at the first and last frames and uses one smoothing width for travel and heading; twist joints stay at rest; face files' and live packets' head and eye rotations are ignored (eyes turn through the eye-look shapes); the live face receiver reads Live Link Face packet version 6 only, over plain UDP with no discovery or authentication; pose correctives apply to captured clips in the engine when the GLB carries the network.
- Four baked LODs; the importer ignores them and builds its own.
- The bust is a sculpted profile, not MHR scan data, faceted at MHR's 1.5 cm chest edges. Its shape controls are size, per-side size
  (`girth_side`), ptosis and cleavage; there is no firmness control, and it keeps its standing form in every pose, with no volume preservation under pose (pose correctives, restore volume but are not bust-specific).
- Every slider at its extreme at once leaves the plausible range: MHR's identity extremes give an
  under-chest crease and a groin bulge. Single sliders at their limits stay plausible.
- `mimic::solve` drags live for a few pins (under 20 ms per step), but many far-off pins take up to
  about 0.2 s. The sliders (a few microseconds) stay the fastest path.
- Without `--textures`, exported MIMIC GLBs have no textures, so character-check reports two
  warnings for each of the twelve materials; with it, the skin, eye and mouth materials are
  textured, and the socket, pupil, cornea and the parts without normal maps still warn.
- Render subdivision smooths only what the cage has: it adds no forefoot or landmark
  detail, has no semi-sharp creases or adaptive levels, and template-indexed calls (expressions,
  correctives) must run on the cage and be mapped across with the stencil.
- The genitals are one parametric layout with seven controls, not scan data. There is no
  pubic hair, no internal anatomy and no male genitalia, they do not respond to pose, and there is no
  Creator card or CLI flag yet (`.gbody` and the C++ API only).
- Selectable in `gamut body --model mimic` and in the Character Creator (Model: MIMIC Human).

## Character Creator and looks

The editor's Character Creator has a Model switch: Mannequin or MIMIC Human. MIMIC Human shows
presets, Randomize (with a Variety spread and a Look too switch that also draws a random appearance), body sliders with measurements and lengths, the 45
identity components, a Skin & eyes card (tone, warmth, flush, freckles, stubble, brows, pores, seed, iris
and hair colours), a Hair card (style, length, density, seed) and an Export card (saved map size,
baked LODs). While a slider is held the preview follows the bare body (about 10 ms); on release it
is dressed with hair and, if Preview maps is on, a 256² skin bake shown as vertex colours.

The Wardrobe card lists the worn garments in dressing order, each with its fit and cut controls
(`mimic::garment_controls(kind)`: cut, length, ease, fabric, pleats, flare, cuff, colour and the
rest of the `wear` keys a garment reads) and a Remove button; Add garment puts on any catalogue
garment, replacing what its slot holds (`mimic::wear`, `take_off`, `worn_order`). The Accessories
card turns the glasses, earring, choker and necklace on and off and edits their sizes and colours. Both write the same `wear`
and accessory lines a `.gbody` stores, so the card and the file stay one source.

The Creator keeps its own undo history of the character (`mimic::EditHistory`, 200 steps of whole
design and look states). An edit is committed when the control is let go, so one slider drag is
one step, and named after what changed (`mimic::describe_change`: "Wardrobe", "Face and Body",
"Open <name>", "Randomize <seed>"). Ctrl+Z and Ctrl+Y (or Ctrl+Shift+Z) act on it while the Creator
has focus; the scene's undo is untouched. Randomize shows its seed; typing a seed and pressing Enter
draws that person again with the current Variety.

A MIMIC `.gbody` is the design text followed by look lines, which older readers skip:

```
look.tone 0.45
look.warmth 0.5
look.iris 0.32 0.22 0.12
look.textures 2048
look.wrinkles 1
hair.style short
hair.length 1
```

API: `mimic::Look`, `write_look`, `parse_look`, `generate(design, look, textures)`,
`preview_colors(body)` and `preview_indices(body, masked)` in `gamut/anatomy/mimic.hpp`.

`look.wrinkles 1` (Creator: Export card, Expression wrinkles; `gamut body --textures N --wrinkles`)
also bakes the expression wrinkle maps with the saved textures, which Gamut blends as the
face moves. The preview never bakes them.

## Fitting a face to a photo

`mimic::fit_photo` (`gamut/anatomy/mimic_fit.hpp`) fits the head identity components, the 21 face shapes, optional expression channels and the head pose to the 478 MediaPipe Face Mesh landmarks of a picture.

```sh
python3 tools/anatomy/fit/detect_landmarks.py photo.png photo.landmarks --model face_landmarker.task
photo_fit photo.landmarks preset=average_female drop=mouthPucker > face.gbody     # also prints the head pose
mimic_look gbody=face.gbody yaw=11 pitch=14 roll=-13 out=fit.png   # the pose photo_fit prints
python3 tools/anatomy/fit/likeness.py photo.landmarks fit.landmarks  # % of eye spacing per region
```

`photo_fit gnm=N` also fits the first N GNM head identity components (ADR-1138) next to the face shapes, with `gnm_prior=` and `identity_prior=` weighting their pull toward zero. Landmark RMS stops discriminating at about 2 % of eye spacing: designs that plainly look like different people score within 0.2 % of each other. `tools/anatomy/benchmark/reference_sheet/likeness_bench.py` therefore reports ArcFace identity similarity and measured facial ratios per reference tile as well (docs/MIMIC_ASSESSMENT.md).

The landmark table (`src/mimic_landmarks.inc`) is regenerated with `tools/anatomy/fit/bake_landmarks.py` when the head topology changes. Landmarks only constrain shape; skin, eyes, makeup and hair come from the look.

`photo_fit` matches landmarks on a neutral head. `tools/anatomy/fit/likeness_tune.py` refines a finished design as it is shown, with its hair, glasses, makeup, pose and lighting. It tries each `face.*` line at plus and minus a step, renders it with `mimic_look recipe=`, scores it with the likeness metric, and keeps a change when the overall score falls by at least 0.02. The step halves after a pass that brings no improvement. The best design is written after every improvement.

```sh
python3 tools/anatomy/fit/likeness_tune.py face.gbody photo.jpg --model face_landmarker.task \
    --look build/rel/bin/mimic_look --out tuned.gbody --passes 2 \
    --look-args "corr=0 light=portrait w=800 h=1000 ss=1 dist=2.0 ty=-0.22 size=512"
```

## Conforming to a mesh

`mimic::conform` (`gamut/anatomy/mimic_fit.hpp`, ADR-2401) turns any triangle mesh into a MIMIC character, the way MetaHuman's Mesh to MetaHuman does. The mesh can be a scan, a sculpt, a photogrammetry head or a character from another tool, with any topology, units or orientation. The result is ordinary `Params`, so the rig, expressions, eyes, mouth, hair, materials, LODs and `.gbody` files all work on it.

```cpp
mimic::ConformMesh scan{positions, indices};   // triangles; winding does not matter
mimic::ConformOptions o;
o.units_per_metre = 100;                        // the mesh is in centimetres
const mimic::ConformResult r = mimic::conform(scan, {}, o);
if (r.ok) save(mimic::write_text(mimic::Design{r.params, {}}));   // r.rms_mm: surface distance
```

- `region = Body` (the default) fits a whole standing body in A or T pose. It fits identity and proportions first, then girths, then the head (GNM components and face shapes), then Head Sculpt handles, and sets the height from the mesh. `region = Head` fits a head with or without neck and shoulders. Target points beyond MIMIC's neck edge are ignored.
- The alignment is found automatically (Y-up or Z-up, four facings). Set `align = false` for a mesh already in MIMIC's frame.
- `prior` sets how strongly the fit stays near the population mean. The default keeps faces plausible. Lower values fit closer: Google's GNM head conforms to 3.6 mm at 1 and 2.6 mm at 0.02.
- A re-meshed, rotated body in centimetres comes back to 1.6 mm RMS in about 8 s on two cores (`tests/anatomy/mimic_conform_tests.cpp`).

From the command line (ADR-2402), with a Wavefront OBJ file, or a `.glb`, `.gltf`, `.fbx` or `.blend` file (ADR-2404; every mesh in the file is used, in its rest pose):

```sh
gamut body --conform scan.obj --save-design scan.gbody            # units guessed from the size
gamut body --conform head.obj --conform-region head --preset average_female --out head.glb
gamut body --conform sculpt.obj --conform-units 100 --conform-prior 0.2 --textures 2048 --out sculpt.glb
gamut body --conform character.fbx --conform-residual --save-design character.gbody    # FBX, GLB, glTF or .blend
```

The design from the other options (preset, seed, design file, sliders) is the starting point, and the fit replaces its shape. The command prints the error before and after each stage and the fitted height. `--save-design` writes the result as `.gbody` for the Creator. `--conform-units 0` (the default) picks metres, inches, centimetres or millimetres from the mesh's size.

In the Studio, the Character Creator's Conform to mesh card does the same (ADR-2406). Pick the file, choose Whole body or Head, and tick Any pose or Exact shape as needed. The fit runs in the background; when it is done, the shape is replaced and the look stays. The units are guessed.

With `pose = true` (`--conform-pose`, body region), the mesh may stand in any pose (ADR-2405). The fit turns 18 joints (spine, neck, head, shoulders, arms, hands, legs and feet) along with the shape. The character comes back in its rest pose, and `ConformResult::pose_turns` holds the mesh's pose for `pose_from_turns`. A body with arms down and a bent knee fits to 2.65 mm instead of 11.75 mm. Fingers, twist joints and the jaw stay at rest, and sitting or crossed limbs may not converge.

With `residual = true` (`--conform-residual`), a last stage adds a per-vertex offset (ADR-2403). It reaches what the parameter spaces cannot: stylised and non-human shapes, or a scan's own detail. Google's GNM head with a 25 mm horn conforms to 0.90 mm instead of 2.96 mm. `residual_smoothing` (`--conform-smoothing`, default 0.3) trades detail for smoothness. The offsets are `Params::residual`, in mm per template position, and `.gbody` stores them as `residual.<position> x y z` lines. Sliders still work on top. The residual stays in absolute mm, so big later changes carry it along rather than refit it.

```sh
gamut body --conform troll.obj --conform-region head --conform-residual --save-design troll.gbody
```

The conform fits shape only. Without `--conform-pose` it needs an A or T pose. Clothes and hair on the mesh are fitted as skin, apart from what the trimming rejects. There is no Creator entry yet. For GLB, FBX and `.blend` files, a file with the body alone fits best, since clothes, hair and eyes in it count as skin.

## Makeup and groom side-sweep

`SkinLook::makeup` (`mimic::Makeup`) paints liner (with width, wing and lower liner), eye shadow, lipstick with gloss, blush and mascara into the skin albedo/roughness. The masks follow the real eyelid rims of the generated head (taken from the lash rig) and the lip landmarks, so they track the face shape. `mimic::makeup_controls()` lists the sliders. In `.gbody` the keys are `makeup.<name> = value` and `makeup.<name>_color = r g b`. `mimic::apply_mascara` darkens and thickens the lashes, and records the amount in `Body::mascara` so expression rows regrow the lashes with the same coat.

`HairShape::bang_side` (-1..1) sweeps the fringe toward one side and lets it hang lower there. `HairShape::tuck` (0..1) combs the side hair behind the ear on the side opposite the sweep.

```sh
mimic_look hair=bob groom=fringe:1.15,bang_side:-0.7,tuck:1 makeup=liner:0.95,wing:0.35,lipstick:0.85,mascara:0.9 lip_rgb=0.45,0.10,0.09
```

## Accessories

`mimic::add_glasses`, `add_earring`, `add_choker` and `add_necklace` (`gamut/anatomy/mimic.hpp`) fit glasses and jewellery to the body they are worn on, and `Look::accessories` adds them in `generate(Design, Look)`. Glasses are centred on the eyes and pushed forward until they clear the face, and their temples hook behind the ears. The choker and chain follow the neck section cut from the skin. Metal parts set `BodyPart::metallic`.

```text
accessory.glasses 1
accessory.glasses.lens_width_mm 52
accessory.glasses.roundness 0.8
accessory.earring 1
accessory.choker 1
accessory.necklace 1
```

`mimic_look acc="glasses;earring;choker;necklace;glasses.wire_mm:1.0"` previews them.

## Design tools

Make people from other people. Every tool returns an ordinary `Design`, and a `FeatureMask` (`parse_features("nose,eyes")`, `face`, `all`) limits it to chosen features.

- `blend(designs, weights, features)` and `mix(a, b, t)`: weighted mixes of saved designs.
- `inherit(a, b, seed, {sex, likeness, variation})` and `inherit_look`: a child of two designs; another seed is a sibling. Height follows the mid-parental target.
- `mirror(d, Symmetric | Flip)`: remove or swap left-right differences.
- `exaggerate(d, k, features)`: caricature (k > 1) or soften (k < 1) about the population mean.
- `randomize(d, seed, features, amount)`: re-roll only the chosen features.

```sh
gamut body --parents mum.gbody,dad.gbody --seed 3 --sex 1 --likeness 0.3 --save-design son.gbody --out son.glb
gamut body son.gbody --features nose --reroll 9,0.6 --exaggerate 1.3 --out son_v2.glb
```

Since ADR-1568 the Character Creator has these tools too, as MetaHuman Creator's blend workflow does. The Blend card takes up to three corners (presets, saved snapshots or random people) on a triangle. Each feature region (body, head, nose, eyes, mouth and so on) has its own handle in the triangle; choose a region, or All, and drag. A handle at the centre keeps the character as it was when blending began (the base); toward a corner, that region takes on the corner's shape; on an edge it is a mix of the two corners. Centre handles resets them, and Keep as base makes the result the new base. `blend_wheel(base, corners, wheel)` is the same operation in the API: a handle's barycentric coordinates b with m = min(b) give the base 3m and each corner b_i − m. The Design tools card has Symmetrise, Flip sides, a Caricature slider (exaggerate about the population mean), Re-roll selected features, Child of corners 1 and 2, and a readout of how far the face is from its base.

## Portrait renders

The Nova relic was removed. `mimic_look recipe=FILE.gbody` renders a full recipe (design, hair, makeup, accessories) as `mimic::generate` makes it, for face-likeness work in the T-pose.

`light=portrait` renders a soft key-light shadow map (the fringe, glasses and bust cast shadows); `shadow=0` turns it off, `shadow=1` turns it on for other rigs, and `keydir=x,y,z` points the key elsewhere. Only the key is shadowed. The fill and rims are not.

Hair is shaded with two shifted Kajiya-Kay lobes whose shift and strength vary with a fibre pattern across the card (u), so highlights break into strands as on real hair rather than lighting a whole card segment at once.

Fibre hair (`fibres=1`, `grow_hair_fibres`) splits each lock into 2 to 12 sub-clumps, one per 1.5 mm of lock width (ADR-1512). Each sub-clump has its own centre in the lock's cross-section and its own slow sway. Fibres leave the root spread over the lock's patch of scalp (ADR-1114) and are drawn 45-85 % of the way toward their sub-clump's centre by about half their length, so the mass breaks into separate strands with gaps between them. Fibre radii are log-normal about the style's root radius (sigma 0.15), and 8 % are fine intermediate hairs at 0.55 times the radius and 60-95 % of the length. Card hair's strand atlas (ADR-1515) groups its strands into meandering clumps, composites them back to front with deeper strands darker, varies their widths and staggers their roots. Since ADR-1546 each clump has a solid core: where the strands lie close together the gaps are filled with the clump's own colour at a lower brightness, so a lock reads as a mass of hair, not a spray of separate fibres. Most strands run the full length of the card and thin out only over its last fifth; one in eight is a shorter broken or growing hair. Strand ends were spread over the last 55 % of the card, so tips showed all over every lock. The skin under the hairline is painted solid only where the scalp mask is dense; the rest of the band gets single fine hairs that thin out into the forehead.

Since ADR-1569 the hairline is irregular: it wanders about 2 mm over a few centimetres and zig-zags about half a millimetre every few millimetres, differently on each side, as a natural hairline does, and both card and fibre hair follow it. Fibres in a lock wander by 1-3 mm and 0.5-1.5 mm, so they cross instead of lying combed and parallel. Flyaways arc 6-30 mm off the mass.

Since ADR-1570 hair colour can be chosen as pigment, as in MetaHuman Creator: `hair_color_from_pigment(melanin, redness)` turns the amounts of eumelanin and pheomelanin into the colour a fibre shows (d'Eon's absorption spectra through Chiang et al.'s absorption-to-colour mapping). Melanin 0 is platinum and 1 is jet black; redness 0 is ash and 1 is ginger. The Creator's Skin & eyes card draws this as a square under the hair colour row, and `hair_pigment_from_color` places an existing colour on it.
Skin tone has a matching square in the same card (ADR-1573): depth left to right, undertone from rose to gold bottom to top.

## Forefoot transfer bake

The toes take a per-vertex displacement baked from the MakeHuman CC0 base mesh
(`engine/anatomy/src/mimic_mh_feet.inc`). Re-run it whenever the MHR template or the ADR-0642
forefoot refinement changes (loading fails if the vertex count no longer matches):

1. Build `tools/anatomy/review/mimic_rest_export.cpp` against `libgamut_anatomy` and run it with an
   output stem, for example `/tmp/ft/rest`; it writes the rest surface with the transfer off
   (`rest.bin`, `rest.json`).
2. `python3 tools/anatomy/bake_mimic_mh_feet.py --rest /tmp/ft/rest --out engine/anatomy/src/mimic_mh_feet.inc`.
3. Rebuild and run `gamut_anatomy_tests`; the two vertex-19000 parity references include the
   transfer delta and must be updated with it.

## Scalp hair and expressions

Expression and FACS rows include the `hair_scalp` and `hair_strands` parts. Each hair vertex copies the delta of the nearest skin vertex, at full weight within 5 mm of the skin and fading to zero at 30 mm, so fringes and sideburns move with the forehead and temples while card tips stay still. Only positions move. Bodies without hair pay nothing.

## Carrying hair onto a reshaped body

`mimic::carry_hair(from, to)` copies a dressed body's scalp hair (cards, strand ribbons, their atlases and the groom record) onto a bare body made from the same template. Each hair vertex moves by the change of its nearest skin vertex. A bob takes about 30 ms, against 0.2-0.3 s to grow, so the Character Creator keeps the hair on while a body slider is held and grows it again on release. The carried hair is translated only, so grow it again for final output.
