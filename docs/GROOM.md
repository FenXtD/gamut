# Gamut MIMIC Groom

Hair is famously hard. This page covers strand hair from guides to rendering, and it is honest about
which parts still look like a haystack.

Strand hair for every region from one system. Part of [Gamut MIMIC](DIGITAL_HUMANS.md).

## Audit (2026-12-18)

- No strand, guide or groom code existed. Character hair is alpha-tested, double-sided hair cards with anisotropic shading, baked into each character's `_Hair` mesh.
- Reusable pieces: camera-facing ribbon expansion in a vertex shader (`render/shaders/ribbon.vert`, `SceneRenderer::submit_ribbons`), the job system for parallel deform, skinned bone transforms for root attachment, and the TAA resolve for sub-pixel strands.
- Status: foundation only. Hair cards remain the shipped look until strands are rendered, simulated and validated together.

## Industry baseline (2026-12-31)

This is the fixed point that later hair work is measured against. Numbers are from `gamut_bench_groom` (Release, 2-core Xeon at 2.9 GHz, the default 224-guide procedural scalp) and the body-hair case in `gamut_groom_tests`. They were taken on the commit that added body hair (ADR-1910).

| Measure | Value |
|--|--|
| Guide sim step, 60 Hz, head sphere (1 thread / jobs) | 0.956 / 0.586 ms |
| Cosserat rod step, same scalp and sway (ADR-1911, added after the baseline) | 6.66 / 3.43 ms |
| Same with the head distance field | 1.472 / 0.900 ms |
| Mid-distance sim LOD | 0.630 / 0.421 ms |
| One 144 Hz frame | 0.439 / 0.236 ms |
| Rebuild every render strand, full LOD (CPU fallback) | 9.97 / 5.16 ms (41-80 M points/s) |
| Half the strands, 6 segments | 2.91 / 1.54 ms |
| Head distance field build | 53 ms |
| Cook the scalp groom | 43 ms |
| MIMIC body hair and peach fuzz, male default | 18 layers, 122 867 strands, 0.58 s |

The references, area by area:

| Area | Best in industry | Gamut | Gap |
|--|--|--|--|
| Strand count and raster | Frostbite Strand Hair in Dragon Age: The Veilguard: up to 50 000 strands per character on a compute software rasterizer, 3 ms at 60 fps for eight assets on console ([Frostbite](https://www.frostbite.com/technology/news/strand-hair-dragon-age-the-veilguard)); deferred software rasterization 4x faster than mesh shaders at 483k strands, 4K ([Lipp et al. 2026](https://arxiv.org/html/2607.04230)) | Hardware-rasterized blended strands with OIT (ADR-0988); shipped characters render cards | Behind: no software rasterizer or visibility buffer; no shipped strand characters |
| Simulation physics | Unreal: Niagara XPBD with Cosserat rods or angular springs in physical units (stiffness in GPa, density in g/cm³) ([Epic](https://dev.epicgames.com/documentation/unreal-engine/hair-physics-in-unreal-engine---overview?lang=en-US)); Stable Cosserat Rods, 1.46 M hair vertices in 7 ms on a GPU ([Hsu et al. 2025](https://dl.acm.org/doi/full/10.1145/3721238.3730618)) | CPU DFTL plus shape matching, grid friction, volume, opt-in wisp self-collision, sag-free rest, distance-field head; stiffness is unitless. Cosserat rods in physical units with twist and a direct block-tridiagonal solve, matching beam theory (ADR-1911), selectable per groom with closed-form sag-free rest (ADR-1912) | Partial: rods match theory, hold the groomed shape exactly and are selectable in the component with distance-field collisions (ADR-1912), with grid friction, volume and turbulent wind (ADR-1913) and wisp self-collision (ADR-1915), and run on the CPU at about 6.5x GuideSim's cost (ADR-1914) |
| Art direction | Unreal 5.7: joint-based groom deformation and blending simulation with animation ([MetaHuman 5.7](https://dev.epicgames.com/documentation/metahuman/hair-art-directability?application_version=5.7)) | Brushes, styles, ties and leader guides; hair rigs built from the groom or authored, skinned onto guides without stretch, blended with the simulation per point (ADR-1916) | At par: both solvers (ADR-1917); the Groom component, Studio and Luau drive auto rigs or the character skeleton's hair joints (ADR-1918), or the joints and keyed clips stored in the `.vgroom` (ADR-1931), keyed in Studio's Hair panel (ADR-1933) |
| Shading | Marschner-family BSDF with dual scattering (Unreal); path-traced hair on RTX 50 linear swept spheres ([NVIDIA](https://developer.nvidia.com/blog/render-path-traced-hair-in-real-time-with-nvidia-geforce-rtx-50-series-gpus/)) | Chiang 2016 fitted BSDF, dual scattering, melanin pigment | At par with raster engines; behind path tracing |
| Shadows | Unreal: voxelized transmittance for every light | Deep opacity maps for the sun and every shadowed spot, point and rect light (ADR-1928), sparse strands and edges at their full fibre count (ADR-1932) | On par |
| LOD | Unreal: auto curve decimation by screen coverage, strands to cards to meshes per LOD ([Epic](https://dev.epicgames.com/documentation/unreal-engine/setting-up-level-of-detail-for-grooms-in-unreal-engine?application_version=5.7)) | Prefix strand LOD, simulation LOD, clump-strand tier chosen by screen size at runtime (ADR-1924), cards as a separate fallback | Partial: card meshes not drawn at runtime |
| Asset binding | Unreal: groom assets imported from Alembic bind to a skeletal mesh through a groom binding asset, so one groom fits several heads; grooms are authored in Maya XGen, Houdini, Ornatrix or Yeti and imported as Alembic curves ([Epic](https://dev.epicgames.com/documentation/unreal-engine/using-alembic-for-grooms-in-unreal-engine)) | A Groom component draws an authored `.vgroom` (`GroomComponent::asset`), rebinding its guides to the component's head or mesh with the authored strand count (ADR-1929). Changed files reload live, and Studio saves grown hair as `.vgroom`, from the procedural head (ADR-1930) or, in mesh space, from a character mesh (ADR-1934). `gamut groom-import` reads Alembic (Ogawa) curves with Unreal's groom attributes into `.vgroom` guides with no Alembic dependency (ADR-1935), and the Hair panel imports them onto the head or mesh (ADR-1936) | Partial: Alembic grooms keep their render strands, guided by the simulated guides as in RE ENGINE and Frostbite (ADR-2304); `fit_groom` carries a groom to other heads by a radial basis deformation between the meshes, like Unreal's binding asset (ADR-2305); the Groom component names the source head in `source_head` (ADR-2306), and heads of other topology fit through the landmark pairs named in `landmarks` (ADR-2310); `gamut groom-fit` fits a file between two OBJ heads of any topology, with landmark pairs (ADR-2309) |
| Hair coverage | MetaHuman: scalp, brows, lashes, beards, peach fuzz | Strand scalp, brows, lashes, beards, body hair and peach fuzz (ADR-1910) | At par or ahead on body hair |

## Model

| Concept | Meaning |
|---|---|
| Region | scalp, eyebrows, eyelashes, moustache, beard, sideburns, body (synonyms: hair, brows, lashes, mustache) |
| Style | density, guide spacing, length, segments, comb direction, lift, droop, width root/tip, clump strength and shape, sub-clumps, curl radius, frequency and flatness, frizz, colour and variation. `region_style(r)` gives a preset |
| Surface | positions, normals, triangle indices, optional per-vertex mask (0..1) where hair grows |
| Guide | a polyline grown from a root on the surface; the simulated and authored curve |
| Strand | 3 guide indices and weights, a clump guide, an offset in the guide frame, length, width, curl phase, seed, colour tint |
| Layer | one region: style, guides and the cooked strands |

`grow_layer(surface, style, seed)` places guides by area- and mask-weighted dart throwing, shapes them from comb, lift and droop and keeps them outside a least-squares head sphere. `build_strands` interpolates render strands. `deform_strands(layer, guides, lod, out)` rebuilds the strand points from any guide positions (rest, simulated or skinned) into a `StrandBuffer` (xyz + width per point, colour per strand).

## LOD

Strands are stored shuffled so any prefix is spread evenly over the surface. `Lod{strands, max_segments}` draws the first fraction and widens the kept strands so the hair's drawn area (width times length, which sets the opacity of sub-pixel strands) holds: by 1/fraction until the widest reaches `Lod::max_width`, about one pixel at the head (`select_lod` assumes a 0.23 m head, the runtime sets it from the camera), and never less than 1/sqrt(fraction) (ADR-1926). On the default scalp the front-on opacity stays 0.66 at a 200 px head against 0.69 at full detail (0.38 with 1/sqrt alone). Segment count can drop per LOD.

Far heads draw a clump tier instead (ADR-1924): `make_clump_tier` measures cards from the strands and returns one card-wide strand per clump on the same guides, and `select_tier` switches to it when the LOD keeps fewer than 10 strands per clump strand (back above 12.5; never at full count). Layers whose clumps cannot stand for the strands (brows, lashes, sparse hair) keep strands. The runtime builds the tier the first time a layer is drawn that small. The clump strands are narrowed to the strands' drawn area (ADR-1926), so the far head keeps the full groom's opacity: 0.70 at a 100 px head with 1 488 clump points (0.69 at full detail, 0.54 for the 3 516 thinned-strand points capped at a pixel wide). Deforming the far head costs 0.037 ms against 0.097 ms (`groom/deform_far_*`).

## Simulation

`GuideSim` simulates guides only; render strands follow. Each step: `sim.step(dt, attachment, settings, spheres, capsules, jobs)`, then `deform_strands(layer, sim.positions(), lod, out)`.

| Setting | Effect |
|---|---|
| `gravity`, `wind`, `wind_turbulence`, `drag` | external forces; wind gusts per guide |
| `wind_eddy`, `wind_eddy_scale` |: divergence-free eddies carried by the wind, sampled per point (`wind_at`) |
| `volume`, `volume_tolerance` |: points denser than at rest are pushed down the grid density gradient, so hair keeps its volume |
| `damping` | velocity loss per second |
| `global_stiffness`, `global_tip` | pull toward the styled pose, fading to the tip |
| `local_stiffness` | how strongly each segment keeps its styled bend |
| `length_damping` | DFTL correction that removes the follow-the-leader jitter |
| `collision_margin`, `friction` | contact with head spheres, body capsules and the head distance field |
| `substeps`, `iterations` | quality versus cost; `substeps` are per 1/60 s and fixed in length, so hair moves the same at any frame rate |
| `kinematic` | follow the styled pose exactly (lashes, brows, far LOD) |
| `rest_blend` | seconds over which a kinematic step eases a moving groom into its rest pose (default 0.15; 0 snaps) |
| `follow`, `follow_angular`, `follow_linear` | share of the head's motion carried to the whole guide each substep (velocity shock propagation); above the speed thresholds it ramps to 1 so whips and dashes stay on the head |
| `hair_friction`, `grid_cell` | grid hair-hair friction: motion across the strand pulled toward the local average, so the groom moves as a mass |
| `self_collision`, `self_radius`, `self_friction` | guide self-collision (ADR-1497, off by default): each guide is a wisp of `self_radius` (3 mm); segments of different guides are kept two radii apart on the side they were on at the last pass, never pushed further apart than in the styled pose, and `self_friction` removes part of their sliding velocity. `stats().self_contacts` and `self_overlap` report the contacts and deepest overlap left after the last pass. Candidate pairs are kept in an exact Verlet list and searched again only when hair has moved past its allowance (ADR-1499); `self_list` (on) switches this off and `stats().self_list_builds` counts the searches |

`settle_rest(settings)` makes the grown pose the equilibrium under gravity (sag-free styling): it solves for the shape targets, not the lengths, so the hair still swings. The runtime runs it for each simulated layer when a groom is built. On a skinned mesh the runtime also fits up to 8 body capsules (neck, chest, shoulders, upper arms) to the skin joints near the groom and passes them to `step` each frame.

Head collisions on a mesh groom use a signed distance field of the head selection: `build_distance_field(surface)` once, then `sim.set_field(&field, head_to_world)` before each step. The field follows the head's shape (long axis, flat back, brow, ears) where a fitted sphere either lets hair sink in or holds it off; an open selection (cut at the neck) does not push hair hanging below the cut. Each point remembers its last sample and skips the field while it provably stays clear of the margin, so the field costs about 0.2 ms per step on the default scalp. The `Groom` component builds the field on a background job (about 54 ms for the 4 000-triangle default head on the 2-core build machine, `groom/field_build`); the hair collides with the fitted head sphere until it is ready.

### Cosserat rods (ADR-1911)

`RodSim` (rods.hpp) simulates guides as discrete Cosserat rods in physical units: points carry mass, segments carry a material frame, and stretch, shear, bend and twist come from the fibre's Young's modulus (`young_modulus`, 3.5 GPa), shear modulus (1.3 GPa), density (1300 kg/m³) and diameter (`thickness`, `tip_thickness`, `thickness_scale`). Curls, kinks and twist are the rod's rest shape, so a helix keeps its handedness and twisting the root turns the whole rod. Each substep is one XPBD Newton step per strand, solved directly: one 6-row block per segment (its stretch-shear and the bend-twist of the next joint) makes the system block tridiagonal, and block-Thomas with Cholesky blocks solves it exactly in linear time. Plain Gauss-Seidel XPBD leaves GPa hair more than 100% stretched and hundreds of times too soft at any affordable iteration count; the direct solve converges in one iteration and is stable at one substep per 1/60 s. Use it with `deform_strands(layer, rods.positions(), ...)` like `GuideSim`.

Checked against beam theory (`gamut_groom_tests` "Cosserat rods"): a clamped 5 cm, 0.5 mm wisp sags within 5.0% of w L⁴ / (8 E I) at 40 segments, and the error falls with refinement (19%, 9.7%, 5.0%); doubling the diameter divides the sag by 4.0008 (theory 4); the first bending mode rings at 48.2 Hz against 45.9 Hz for the continuous beam (the discrete rod is about 12% stiffer); a 1 cm, 80 µm hair stands and a 30 cm one hangs; stretch stays below 1e-5. XPBD is implicit Euler: a 46 Hz mode loses e^-1 of its amplitude in about 0.06 s at 9.6 kHz, so stiff fine hair rings less than real hair.

`RodSim::settle_rest` makes the groomed pose the exact equilibrium under gravity in closed form (ADR-1912): each joint's rest curvature is lowered by the moment of the hair beyond it times the bend or twist compliance, so an 80 µm hair groomed as a 9.6 cm arc, which sags 62 mm without it, drifts 4e-5 mm with it. `set_field` collides the rods with a head distance field, and contacts keep segment lengths, so a strand that starts inside a collider bends around it instead of stretching.

Set `SimSettings::solver = Solver::Rods` (or the component's `solver = rods`) to run the rods inside `GuideSim`: teleports, kinematic layers, the rest-pose LOD and followers work as with the guide solver, and `positions()` and the stats read the same. `SimSettings::rods` holds the material; its `thickness` 0 takes the layer's root and tip widths. On the default scalp with the procedural head's field, the styled hair holds within 5e-5 mm with 2e-6 stretch. Grid friction and volume run on the rods once per 1/60 s, and the wind gusts per guide and carries eddies as for the guide solver (ADR-1913): in a 6 m/s wind, volume cuts the packing excess from x1.138 to x1.107. Friction changes stiff rods little, about 1% of neighbouring tips' relative speed in a gusting wind, because they answer gusts quasi-statically. `self_collision` runs the guide solver's wisp pass on the rods once per 1/60 s and turns each pushed segment's frame with it (ADR-1915): a rod blown against a post stays 5.8-6.0 mm (two 3 mm radii) from its axis and slides around it, as a strand pressed on a round obstacle does, and a scalp in 6 m/s wind keeps 538 contacts with at most 0.40 mm overlap and 2.7% stretch, for about 0.7 ms more per step. Rods cost 6.18 ms (one thread) or 3.19 ms (jobs) per step on the default scalp against 0.95 / 0.58 ms for the guide solver, with the blocks assembled in closed form in each segment's frame (ADR-1914) (`groom/rod_step`, `groom/sim_step`, 2-core build machine).

Procedural heads collide with their own distance field (`unit_head_field`, ADR-1912): the head is an ellipsoid of 0.9 x 1 x 1.08 radii, and the sphere it used before embedded 137 of the default scalp's 372 roots by up to 7.9 mm, stretching those guides by about 69% with either solver. The field is built once per process on a background job (about 50 ms) and scaled to each head; the sphere is used until it is ready.

## Art-directed animation

ADR-1916. Hair can be keyed or driven procedurally and still react physically, as Unreal 5.7 does with joint-based groom deformation.

1. Build a rig: `auto_rig(layer, RigSpec{.chains = 12, .joints_per_chain = 6})` clusters the guides by shape and runs a joint chain along each cluster, or fill `HairRig::joints` (groom space, parents first) and call `bind_rig`. Each guide follows its one or two nearest chains (`chains_per_guide`, `falloff`), each point the two joints either side of its arc-length fraction.
2. Pose it each frame: `forward_kinematics(rig, local_rotations)` (rotations relative to the bind pose, in the parent's frame), then `pose_guides(rig, layer, pose, out)`. Roots stay on the skin and segments keep their rest lengths (`keep_lengths`).
3. Blend: `sim.set_animation(out, weights)` before `sim.step`. The animated pose becomes the shape target, so the stiffness pulls toward it and the hair swings around the animation. `weights` pin points to it: 1 follows exactly, 0 is free, values between close that share of the gap per 1/120 s. `ramp_weights(layer, root, tip, curve)` holds the roots and frees the ends (or the reverse). Lower a weight to hand the motion back to the simulation; positions and velocities both blend, so nothing pops. `set_animation({})` ends it.

Kinematic layers (brows, lashes, the rest-pose LOD) and snaps follow the animation, and `settle_rest` keeps it. On the default scalp, posing the rig costs 0.15 ms and a fully animated step 1.55 ms on one thread against 0.95 ms (`groom/rig_pose`, `groom/sim_step_animated`, 2-core build machine). 
With `solver = rods` (ADR-1917) the animated pose becomes the rods' rest shape each frame: `RodSim::set_pose` rebuilds rest frames and Darboux vectors from it, keeping the sag-free offsets of `settle_rest`, so bending and twisting stiffness pull toward the animation, and the pins blend positions and velocities once per frame, turning frames with them. Rods settle within 1.4e-7 m of a pose 0.074 m from rest, move there over several frames rather than snapping, and pinned points follow within 1.9e-9 m; an animated rod step costs 7.2 ms on one thread and 4.3 ms on jobs (`groom/sim_step_rods_animated`).

### From the Groom component

ADR-1918. Set the component's `rig`:

| `rig` | What poses the hair | Fields |
|---|---|---|
| `none` | nothing (default) | |
| `auto` | joint chains built through every simulated layer's guides | `rig_chains`, `rig_joints`; `rig_sway` (radians at the tips) and `rig_sway_rate` (per second) swing each chain out of step with its neighbours; `rig_bend` (groom-space axis, length = angle at the tips) bends them all |
| `skeleton` | the skin joints whose names start with `rig_bones` (default `hair`), surface `mesh` only, on the scalp | keyed in a DCC tool and played by the character's Animator like any other joint |
| `file` | the joints stored in the `.vgroom` layer's `rig` (ADR-1931) | `rig_clip` picks the clip; Studio's Hair panel adds a rig to the file and keys its joints (ADR-1933) |

`animation_root` and `animation_tip` ramp the pins from root to tip (1 plays the animation exactly, 0 only pulls through the stiffness). Wind, eddies, volume, LOD, shading and these animation fields are live: changing them no longer regrows the hair (`same_build`), so scripts can tween them, for example `entity:set("Groom", {rig_bend = {0.6, 0, 0}, animation_tip = 0.3})` for a hair toss. Studio's Hair panel has an Animation section with the same controls. Posing the auto rig and handing it to the simulation costs 0.17 ms per frame on the default scalp (`groom/component_rig_sway`). Skeleton bones are posed relative to the head joint, since the roots already carry the head.

## Structures

ADR-1116. Hair that is woven or gathered is generated as curves and turned into a layer with `structure_layer(surface, curves, style, seed)`:

| Generator | Makes | Main controls |
|---|---|---|
| `braid(BraidSpec)` | three-strand plait (`Weave::Plait`) or two-strand rope twist (`Weave::Twist`) along a spine | `width`, `end_width`, `pitch`, `strand_radius`, `tightness`, `twist`, `fibres`, `tail`, `tail_spread`, `dutch`, `feed` (French), `catchment` |
| `gather(GatherSpec)` | the given scalp roots pulled into a band, then a ponytail, a braided tail or a bun | `tie`, `tie_radius`, `sweep`, `tail_direction`, `tail_length`, `tail_spread`, `hang`, `wave`, `bun_radius`, `bun_turns` |
| `locs(LocSpec)` | a rope of coiled fibres from each root | `length`, `rope_radius`, `coil_pitch`, `fibres`, `lift`, `hang`, `frizz` |

Every curve records how much of it is held to the head (`CurveBuffer::ties`): the woven part of a French braid, the hair up to a ponytail's band, the whole of a bun. The layer's guides get `Guide::tie`, and `GuideSim` moves points 0..tie rigidly with the attachment, so the rest swings from the band. `braid_strands` returns just the plait centrelines for previews and guide-only LODs.

ADR-1117. With `bundle` set (default for braids and locs, always for a braided tail) each structure adds a zero-width core curve first and its fibres follow it (`Guide::leader`). `GuideSim` simulates only the core; each follower is carried piecewise rigidly in the core's transported frame, so the weave cannot come apart in motion.

ADR-1118. On a MIMIC Human, `mimic::hair_scalp(body, options, scalp)` gives the roots inside the groomed hairline, the head frame and the skin's signed distance. Put the distance in `HeadFrame::skin` and the generators keep `clearance` off the real skin rather than the fitted sphere; `head_path(head, from, to, offset)` lays a spine over the scalp for a French braid or cornrow.

## Render resolution

ADR-1120. Render strands resample their guides, so `Style::render_segments` (0 = same as `segments`, up to 255) sets their points independently: a type VI curl on 6 cm hair draws 115 segments from 16 guide segments, and the simulation cost does not change. `strand_segments(style)` gives the effective count. The renderer's chunk mesh takes up to 256 points per strand. `select_lod(pixels, quality, style)` keeps 6 points per curl turn while the helix is wider than about a pixel on screen, fading back to the plain size rule as it shrinks.

## Curl types

ADR-1119. `apply_curl(style, CurlType::V)` sets a style's curl from the De La Mettrie hair shape types (I straight to VIII tightest), or `apply_curl(style, CurlMeasure{cd, i})` from a measured curve diameter (metres) and curl index. It raises the render strands' `render_segments` (up to 255, the guides keep `segments`) and returns the points per turn the strands get; below about 6 the curl aliases. At 6 cm types II-VII fit; type VIII (about 79 turns) needs hair under about 2.5 cm or accepts a looser look. `curl_measure(style)` and `curl_type_of(measure)` go the other way.

ADR-1124. Wavy hair waves in a plane: `Style::curl_flatness` (0 a round helix, 1 a flat S-wave) shrinks the curl's second axis, on the CPU deform and the GPU shader alike (`style2.z`). `natural_flatness(CurlType)` gives a starting value (II 0.85, III 0.65, IV 0.35, coils 0); set it after `apply_curl`, whose measure is the helix's. Documents keep it as `curl_flatness`.

## Sub-clumps

ADR-1125. Real hair clumps at more than one scale: wet or oiled hair, curls and locks form small strand groups inside the larger shapes. `Style::sub_clump` (0..1), `sub_clump_shape` (the pull's growth along the strand, like `clump_shape`) and `sub_clump_size` (metres across) add a second level: seed strands are thrown a sub-clump size apart inside each guide clump and every strand pulls toward its nearest seed's interpolated curve, so the groups follow the guides' fan-out and converge at the tips (a 2.5 cm test: nearest-tip spacing 6.6 mm loose, 0.8 mm sub-clumped). Roots never move. GPU records carry the seed index (five vec4s per strand); the shader samples the seed's curve.

## MIMIC hairstyles

`mimic_groom(body, hair)` grows the MIMIC Human hairstyle's locks, takes the skin above the hairline as the scalp and returns a groom with `strands_per_cm2` strands per cm² (150 by default). The style comes from `hair_texture`: clumping, sub-clumps, curl flatness and afro strand curl follow the MIMIC curl, and the root and tip colours follow the hair shape. Guides keep at least six points per curl turn, up to `kMaxGuideSegments` (128).

`mimic_face_groom(body)` does the same for the face. Each brow hair and lash becomes one strand on its exact path, and each beard card becomes a lock of strands. `card_curves` reads any ribbon card part back as curves.

`mimic_body_groom(body, options)` grows body hair and peach fuzz (ADR-1910) as strand layers on the body's own skin, one layer per tract and side: `upper_arm`, `forearm`, `hand`, `thigh`, `shin`, `foot` (`.L`/`.R`), `underarm`, `chest`, `abdomen`, `back` and `peach_fuzz`. A tract is the skin skinned to its joints, with a density mask from the skeleton (back of the hand and the proximal phalanges, never the palm; a sternum patch with a halo round each areola; the trail along the linea alba; the axillary hollow; the face except the lips and lids) and a per-vertex flow after the hair-stream charts: forearm hair points to the wrist and the little finger, shin hair down and out, chest hair down to the sternum, the trail up to the navel from below and down to it from above, and underarm hair radiates from the hollow. `Surface::flow` holds that direction per vertex; when present it replaces the style's `comb` for each guide. Terminal hair is 50-70 µm across and 5-28 mm long (coarse and curled on the chest, abdomen and under the arms); vellus is 22 µm, about 2.6 mm and nearly unpigmented. `amount` sets density, length and coarseness together; per-tract multipliers shave or thicken a tract. `MimicBodyHairOptions::for_body` picks male or female defaults from `Body::params.sex` (no trunk or underarm hair on the female profile). The male default grows 18 layers and about 123 000 render strands in about 0.6 s on the 2-core build machine. From the CLI: `gamut body --model mimic --groom out.vgroom --body-hair 0.6 --peach-fuzz`.

## Procedural hairstyles

ADR-2663. `grow_hairstyle(body, style, hair, options)` grows a haircut described like a barber would describe it, on any MIMIC head, and returns the same `MimicGroom` as `mimic_groom`. `hairstyle_preset(name)` gives one of 27 starting points (`hairstyle_names()`): `long_straight`, `center_part`, `side_part`, `bob`, `a_line_bob`, `pixie`, `buzz`, `crew_cut`, `undercut`, `slick_back`, `bangs`, `curtain_bangs`, `shag`, `wavy`, `curly`, `coily`, `afro`, `ponytail`, `high_ponytail`, `pigtails`, `bun`, `half_up`, `mohawk`, `mullet`, `locs`, `box_braids` and `cornrows`. Every field can be changed from there:

- Length: `length` (crown), `fringe_length`, `side_length`, `nape_length`, `layering` (0 one length, 1 fully graduated), `length_variation`.
- Cut: `cut_height` and `cut_angle` (a blunt cut plane in head radii; a positive angle is an A-line, longer at the front), `undercut` and `undercut_length` (clipped sides and back), `strip` (a mohawk's standing strip).
- Comb: `parting` (`None`, `Center`, `Side`, `Zigzag`) with `part_x` and `part_depth`, `sweep_back` (slick-back), `fringe` and `fringe_side`, `tuck` (behind the ears), `swirl` (crown whorl), `lift`, `volume`, `stiffness`, `gravity`.
- Gather: `gather` (`Ponytail`, `Pigtails`, `Bun`, `HalfUp`) with `tie_height`, `tie_side`, `tail_lift`, `tail_spread`, `band_radius`, `bun_radius`, `loose` (face-framing pieces left out) and `half_up`.
- Sections (ADR-2674): `sections` (`Locs`, `Braids`, `Cornrows`) with `section_size` (metres between sections, or between cornrow rows), `rope_radius` and `braid_pitch`. The scalp is parted into sections and each section's hair becomes one rope, built by the structure generators: `locs(LocSpec)` around the section's traced path (new `LocSpec::cores`), a hanging three-strand `braid(BraidSpec)` whose fibres root across the section, or an underhand (Dutch) plait laid over the crown from the front hairline to the nape that picks up its row's hair as it goes (`BraidSpec::feed`) and hangs on down the back. Every fibre rides its rope's core (ADR-1117) and the scalp between the sections stays bare. The gather, parting, fringe and curl settings do not apply.
- Texture: `curly` (the ADR-1124 curl type, 1-12), `curl` and `curl_scale`, `clump`, `sub_clump`, `frizz`, `root_color`, `tip_color`.

Guides start one per scalp root about `root_spacing_mm` apart and are traced in `step_mm` steps through a comb field, with bending stiffness, gravity and collision against the head and shoulders. Hair lies in a shell that thickens with distance travelled, so upper hair covers lower hair. The face is kept clear: hair that would fall over it frames it instead, and a fringe stops at the brows. Parting sides, clipped hair, each pigtail, loose pieces and the face-framing hair carry their own `Guide::group`, and `build_strands` interpolates only within the nearest guide's group, so a part stays a part. Curls are built at the lock: each guide spirals at its curl type's radius and pitch, neighbouring guides share the phase, and `Style::curl_coherence` keeps strands of one clump in step, so curly types form ringlets instead of fuzz.

`GAMUT_HAIRSTYLE_LOOKDEV=<pixels> gamut_groom_tests -tc='*gallery*'` renders every preset through the look development renderer to `test_output/hairstyle_<name>_{front,side,back}.ppm`; `GAMUT_HAIRSTYLE=bob,afro` picks presets and `GAMUT_HAIRSTYLE_VIEWS=fs` the views.

## Rendering

ADR-0369. Strands render through the existing skinned-instance path:

1. `make_strand_chunk_mesh(points)` once per point count: 64 strands of `points` points, two vertices per point.
2. Each frame `pack_strand_chunks(buffer.points, buffer.colors, points, palette)` lays the `StrandBuffer` out as joint palettes, `strand_chunk_matrices(points)` matrices per chunk.
3. Submit every chunk with `submit_skinned(chunk_mesh, material, model, palette_span, bounds, motion_id)`, one stable `motion_id` per chunk. The material sets `hair = true`, `vertex_stage = renderer.strand_vertex_stage()` and `shader_params[0] = {min_pixels, 2 tan(fov/2) / render_height, shadow_min_width, 0}`.

| Material field | Effect |
|---|---|
| `hair` | hair shading model instead of the surface BRDF |
| `hair_tilt` | cuticle tilt in radians: shifts the primary and secondary highlights apart |
| `hair_scatter` | multiple scattering: brightens and softens light hair |
| `hair_shadow_density` | how fast light dies inside the hair volume (1/m) |
| `roughness` | longitudinal width of the highlights |

Strands thinner than a pixel are drawn one pixel wide and keep their true share of it through a per-strand dither that TAA resolves. Without TAA (Low and Medium tiers) the runtime draws them solid instead, and `RenderSettings::hair_detail` lowers strand counts on those tiers.

## Scene component

ADR-0370. Add **Groom** (category Character) to an entity; for a character, add it to the head joint entity so it follows the head.

| Field | Effect |
|---|---|
| `regions` | comma-separated: scalp, eyebrows, eyelashes, moustache, beard, sideburns, body |
| `seed` | changes the random growth |
| `surface` | `head`: grow on a procedural head sphere; `mesh`: grow on this entity's skinned mesh |
| `bind_joint`, `bind_weight` | mesh mode: grow on triangles skinned to this joint and its children with at least this weight |
| `face_forward` | mesh mode: the face direction in the mesh's bind space, used by the region masks |
| `head_radius` | size of the procedural head the groom grows on (metres) |
| `length_scale`, `density_scale`, `width_scale` | scale every region's preset |
| `root_color`, `tip_color` | override the preset colours when alpha is above 0 |
| `curl` | curl radius in millimetres (not applied to brows and lashes) |
| `simulate`, `stiffness`, `wind`, `gravity` | guide simulation; brows and lashes always follow the head |
| `solver` | `guides` (default): DFTL with shape matching, grid friction, volume and self-collision; `rods`: Cosserat rods in physical units with sag-free styling (ADR-1912), the same friction, volume and wind (ADR-1913) and self-collision (ADR-1915) |
| `scene_wind` | how much the scene wind, its gusts and wind zones add to `wind` (default 1, 0 = only `wind`) |
| `quality` | LOD bias: 2 keeps full detail twice as far away |
| `sim_pixels` | below this projected head height (pixels, default 24) the hair follows its rest pose instead of simulating; 0 keeps simulating at any size |
| `roughness`, `shift`, `scatter` | hair shading |

Masks come from `region_mask(surface, region, head_sphere, forward)` until heads carry painted masks. On a character mesh the head selection also holds the face, jaw and neck, which pull a plain sphere fit down and forward, so the scalp mask reads its hairline from `fit_head_sphere`, a sphere refitted to the points above the previous centre (ADR-1504). `Style::sweep` (0 to 1) turns roots in front of the head's centre from `comb` toward back and over the head, so hair on the forehead lies away from the face; the mesh scalp uses sweep 0.8, lift 0.15 and 100 strands per cm², and the procedural head keeps its preset. On mesh heads the guides also grow against a distance field of the selection (`grow_layer(..., field)`, ADR-1505): each guide point stays 1.5 mm or more above the skin and, while the skin is within 25 mm below it, is drawn down to the top of a band that thickens towards the tip with `lift` (0.6 x lift x length at the tip), so hair lies over the ears and the back of the skull instead of leaving along the tangent of a sphere. `gamut_mimic_gpu_tests` renders such a groom as `mimic_groom.png` (`GAMUT_GROOM_REGIONS`, `GAMUT_GROOM_QUALITY` for review runs). When the skin has two eye joints (named like "eye", not a lid, brow, lash, end or aim joint), the brows and lashes are placed from their bind-pose centres instead (`eye_region_mask`, ADR-1506): brows in a band about 10-23 mm above each eye for 64 mm between the eyes, from just inside the eye to past its outer corner with the tail dropping, and lashes along the upper lid margin, both on forward-facing skin in front of the eye; all distances scale with the distance between the eyes. The LOD keeps every strand while the head is 600 px or more tall and falls with the square of its size below that (`select_lod`). The strands it drops thin out first: the last 10 % of the kept prefix fades to zero width at its fractional end, so a moving camera changes detail without popping strands. The simulation has its own LOD (`select_sim_lod`): below 100 px it runs half the substeps, with the stiffness compounded for the longer substep so each frame pulls as far (0.86 to 0.59 ms per step on the default scalp, `groom/sim_step_half`), and below `sim_pixels` the guides follow their rest pose, easing into it over about 0.15 s rather than popping. `quality` and the `hair_detail` render setting scale both thresholds, and a tier is left only 25 % past its threshold. Hair that can neither show in the view nor shadow it (its guide box, padded by the farthest a strand strays, is outside the view frustum, and swept along the sun direction it stays behind one plane of the view frustum cut at the sun's shadow distance) keeps simulating but is not rebuilt or drawn; when it comes back the GPU path writes both palette regions so it reappears without a motion streak. Guides that are bitwise unchanged since the last build at the same LOD (a still head, hair that has come to rest, rest-pose LOD, or a second view in the same frame) are not rebuilt: the CPU path keeps its strands, palette and chunk bounds, and the GPU path skips the deform once both palette regions hold those guides (ADR-1500). `ExtractStats::groom_reused` and `groom_rebuilt` count the layers.

## Skin binding

ADR-0974. With `surface = mesh`, put the Groom on the entity that has the character's skinned `MeshRenderer` (not on the head joint). The runtime selects the triangles skinned to `bind_joint` and its children, grows the regions on them, and binds each guide root to its triangle with barycentric coordinates and a rest frame. Every frame it skins those vertices on the CPU and moves each root with its triangle, so a beard follows the jaw and scalp hair follows the head. Morph targets apply before skinning: the runtime keeps each target's deltas for the vertices the roots read only, and each frame adds them with the weights the mesh renderer uses (the entity's `MorphWeights`, else its parent's, else glTF node weights, else the mesh defaults). Facial hair and brows follow expressions, and scalp hair follows brow and forehead shapes. Corrective shapes driven by joint rotations add the weights the renderer derives from the posed joints. A mesh without a skin uses the entity transform. If the mesh, joint or geometry cannot be found, the groom is skipped with one warning.

## Implementation plan

| Step | Status |
|---|---|
| Foundation: regions, growth, interpolation, LOD, `.vgroom` | done |
| Guide simulation | done |
| Strand rendering and hair shading | done |
| Physically fitted strand shading: absorption from colour, fitted TT/TRT lobes, dual scattering | done |
| Runtime: `Groom` scene component, head-joint attachment, per-frame sim, screen-size LOD, parallel deform, serialization | done |
| Quality-tier budgets and solid strands without TAA | done |
| Card fallback: cards and a strand-baked atlas from the groom, posed by the guides (`make_cards`) | done |
| Clump-strand tier: one card-wide strand per clump on the same guides (`clump_strand_layer`) | done |
| Low tiers at runtime: clump strands chosen by screen size (ADR-1924) | done |
| Opacity-preserving strand thinning and area-matched clump strands (ADR-1926) | done |
| Card meshes (alpha-tested, atlas) drawn as the lowest runtime tier | done (ADR-2308) |
| All-region proof on a head: scalp, brows, lashes, moustache, beard, sideburns, body (ADR-2311) | done |
| Skin binding: grow on the character mesh, roots follow skinned triangles | done |
| Studio Hair panel: looks, regions, colours, shape, sim and shading controls, per-region cost and warnings | done |
| Layers from authored curves; MIMIC Human hair locks as engine guides | done |
| Substep-consistent solver: DFTL and bend reactions summed per substep, energy-free hair friction | done |
| Flyaways: sparse break-away layer with lift, wander, frizz and loose sim settings | done |
| Curve widths deal strands as locks; MIMIC lock widths drive hair density | done |
| MIMIC fibre roots cover lock patches; parting is a line | done |
| MIMIC baby hairs at the hairline; parting slopes into the mass | done |
| Hair structures: plaits, rope twists, French and Dutch braids, ponytails, braided tails, buns, locs; tied guides in the simulation | done |
| Leader guides: woven fibres ride a simulated core | done |
| Structures on a MIMIC Human's real scalp: scalp export, skin clearance, scalp spines | done |
| Measured curl types I-VIII (curve diameter, curl index) with `apply_curl` | done |
| Render strands finer than guides (`render_segments` up to 255, 256-point strands) with curl-aware LOD | done |
| Planar S-waves: `curl_flatness` 0 helix .. 1 flat wave, CPU and GPU | done |
| Two-level clumping: sub-clumps toward seed strands inside guide clumps, CPU and GPU | done |
| Wind eddies: divergence-free travelling turbulence sampled per point | done |
| MIMIC hairstyle to strand groom in one call (`mimic_groom`) | done |
| MIMIC brows, lashes and beard as strand layers (`mimic_face_groom`) | done |
| Volume preservation on the friction grid | done |
| Behaviour presets per hair type and length; wet hair for motion, shape and shading | done |
| Guide brushes: comb, cut, length, lift, smooth, puff, clump, curl, straighten, frizz, relax, density paint | done |
| Studio: live LOD readout (ADR-1627) | done |
| Studio: viewport brush on groom files, one undo step per stroke (ADR-2313) | done |
| Studio: in-panel preview on a neutral head, rendered on change (ADR-2314) | done |
| Art-directed animation: hair rigs (auto chains, authored chains), length-keeping guide skinning, simulation blended with animation per point | done |
| Rods follow the animation (rest shape and pins) | done |
| Hair rigs in the component, Studio and Luau (auto rigs, skeleton hair joints, live fields) | done |
| Groom components draw authored `.vgroom` assets, bound to their head or mesh | done |
| `.vgroom` hot reload; Studio "Save groom" | done |
| Studio saves hair grown on a character mesh (ADR-1934) | done |
| Alembic groom import, `gamut groom-import` (ADR-1935) | done |
| Studio Alembic import in the Hair panel, fitted to the head (ADR-1936) | done |
| Animated Alembic grooms as looping guide caches played through the simulation (ADR-2312) | done |
| Authored render strands: the file's strands kept as drawn, guided by the guides' rotation along their length, stored in `.vgroom` (ADR-2304) | done |
| Authored render strands deformed on the GPU by their own compute shader, matching the CPU deform (ADR-2307) | done |
| Fitting one groom to several heads: radial basis deformation between head meshes, roots on the target scalp, lengths kept (ADR-2305) | done |
| Groom component and Studio field naming the source head of a fitted groom (ADR-2306) | done |
| `gamut groom-fit`: a `.vgroom` fitted between two OBJ heads, with landmark pairs for other topology (ADR-2309) | done |
| Landmark pairs in the component (and so the Studio inspector) for source heads of other topology, `landmarks` (ADR-2310) | done |
| Authored rigs and keyed clips stored in `.vgroom` (rig `file`) | done |
| Keyframing hair joints in Studio (ADR-1933) | done |
| Head follow, grid hair friction, sag-free styling, body capsules | done |
| Roots follow morph targets and expressions | done |
| Volume preservation (grid pressure solve) | tried, not adopted; per-point rest-density targets adopted in ADR-1129 |
| GPU interpolation from guides | done |
| Release benchmarks per tier on GPU hardware | planned |
| Deep opacity map for strand sun shadows | done |
| Full-strength deep opacity shadows at sparse strands and hair edges (ADR-1932) | done |
| Anti-aliased strands: exact pixel coverage, order-independent blending | done |
| Strand visibility buffer / software raster for far, dense hair | reference raster done (ADR-2315); GPU compute pass next |

## Shading

Strands use `hair_bsdf` in `pbr.frag`, a real-time fit of the Chiang et al. 2016 fibre model. The base colour is treated as the hair's multiple-scattered albedo and inverted to an absorption coefficient, so dark hair absorbs instead of being tinted. R is the cuticle reflection; TT is evaluated at the fibre centre (Frostbite 2019) with a Gaussian azimuthal lobe whose height and width are polynomials of the half difference angle and azimuthal roughness; TRT uses a narrowing sharpness term. Multiple scattering follows Zinke et al. 2008 dual scattering, with the strand shadow factor converted to an optical depth for the forward-scattered spread and fitted average forward and backward attenuations. `tools/groom/fit_hair_bsdf.py` regenerates the fits (`fit`), compares the model with the numerically integrated reference in `hair_reference.py` (`check`) and renders a hair-ball comparison (`render out.png`). Azimuthal L1 error against the reference fell from 27-65 % (previous Karis 2016 fits) to 7-18 % across blond, brown and black hair at roughness 0.25-0.7.

Sun shadows from strands go through a deep opacity map: one sun-space map fitted to the hair in view holds the first hair's depth and the fibre count in three layers behind it (0-1 cm, 1-4 cm, the rest). Strand fragments and every other lit surface read the number of fibres n between them and the sun and take exp(-0.7 n) of its light; the hair BSDF's dual scattering uses the same n. `RenderSettings::hair_opacity_map` turns it off (strands then cast into the cascades), `hair_opacity_resolution` sets the map size. Spot, point and rect lights do the same (ADR-1928): when a shadowed local light sees strands, the deep opacity atlas doubles in width and its right half holds a hair tile per local shadow tile, drawn from the light. Strands leave the local depth tiles; every receiver multiplies the opaque lookup by exp(-0.7 n) from the light's hair tile, and hair takes one depth tap toward the light for solid casters. Without local hair (or with the map off) hair under spot and point lights falls back to ADR-1004's three taps moved 2 mm, 1 cm and 3 cm toward the light. The first hair is the nearest of the four texels the layer read blends (ADR-1932), so a strand narrower than the gap to its neighbour keeps its whole shadow. Measured in linear light, a spot light through straight sheets keeps 96.1%, 92.6% and 21.3% under 10, 20 and 400 strands, within 13% of the geometric fibre count.

Each strand also carries an appearance record (ADR-2624). Its colour runs from the style's `root_color` to `tip_color`, times the strand's own tint; before, `tip_color` was stored but every strand drew in its root colour. Its ambient occlusion is baked at rest when the layer is cooked: the rest strands are splatted into a fibre density grid (cells of about 4 mm, at most 112 a side, optical depth 0.7 per fibre crossing), and each strand's root, middle and tip march 10 cosine-weighted rays up to 6 cm over the hemisphere facing away from the head, which blocks them. On the default scalp the mean occlusion is about 0.50 at the roots, 0.77 at the middle and 0.97 at the tips. The bake takes 54 ms for 20 197 strands on two cores, once per cook, and costs nothing per frame. The three samples and a 6-bit per-strand random are packed as an exact integer into one float. `strand.vert` interpolates the occlusion along the strand and passes it to the shading model, which scales the ambient and environment reflection by it. The same random scales each strand's roughness (0.85-1.15x) and cuticle tilt (0.7-1.3x), so the highlight breaks into strands instead of one painted band. Sun and local-light shadows now keep opaque casters apart from hair: the dual-scattering term only spreads light that hair let through. Before, the head's own shadow counted as hair in front of the far side, so light "scattered forward" through the skull. Local lights also used to cut their whole response by the hair transmittance and lose the forward-scattered part.

Long hair on the procedural head drapes (ADR-2626): with `Style::drape`, guides past about 9 cm are pulled down onto the band the hair beneath fills, as mesh heads do through their distance field, so shoulder-length hair falls along the skull instead of standing off it.

Frizz is spread over the strands (ADR-2627): 94% of them, chosen by seed, take 0.4x the style's frizz and 6% take 3x, so the outline is smooth with a few strays, not uniformly fuzzy.

Close up, strand segments longer than about 6 pixels on screen are drawn as 2 to 4 pieces on the Catmull-Rom curve through the points (ADR-2625). Curls and long strands stay round without cooking, simulating or storing more points. The chunk mesh for a subdivision is cached per point count. Far away, and at partial strand LODs, the plain mesh draws, with its original vertices bit for bit. `SceneRenderStats::groom_subdivided_layers` counts the subdivided draws.

Strands are anti-aliased without dither. Each ribbon is drawn a pixel wider than the hair, and every fragment computes the share of its pixel the fibre covers (a box filter across the strand). Fully covered fragments draw opaque in the forward pass and write depth. The rest go through four passes: the nearest strand's view distance (`hair_front`), the product of (1 - coverage) over all strands in the pixel (`hair_coverage`), the shaded colour summed with a weight of coverage times 2^(-distance behind the nearest strand / 4 mm) (`hair_accumulate`), and a composite of the weighted mean colour over the scene by the total coverage (`hair_resolve`). The weight scheme follows McGuire and Bavoil 2013, with the outer hair layer dominating as in Frostbite 2019. Thin hair is then smooth and stable from frame to frame without TAA. `RenderSettings::strand_blend` turns it off; GLES, MSAA, debug views and planar reflections keep the dithered coverage.

## Look development render

ADR-2661. `render_lookdev(layers, meshes, view_proj, eye, lights, settings, image)` is the close-up reference: deep opacity maps from every light and a dome of shadowed sky lights, strand points shaded with the Chiang fibre BSDF (`fibre_bsdf.hpp`) and a forward-scattering term, Catmull-Rom strands drawn as box-filtered ribbons into per-pixel fragment lists, depth sorted and composited over supersampled meshes that the hair shadows. `portrait_lights()` gives a key, fill and rim rig. Use it for review renders, thumbnails and the style gallery; the far-hair raster (ADR-2315) stays the reference for sub-pixel distant hair. `GAMUT_GROOM_LOOKDEV=768 gamut_groom_tests -tc='*review*'` writes `test_output/groom_lookdev_{front,side,back}.ppm`, and `tools/groom/review_sheet.py` lays renders out as a sheet.

## Format

`.vgroom` is JSON: `{"format": "gamut.groom", "version": 1, "layers": [{"region", "style", "seed", "strands", "guides", "rig", "authored"}]}`. Cooked render strands are not stored; they are cooked from the mesh and seed, deterministically. `authored` (optional, ADR-2304) holds the layer's own render strands: `points_per_strand`, the points' bounds `min` and `max`, `points` as base64 little-endian uint16 x, y, z triples quantised to those bounds, strand after strand, and optional `widths` and `colors` (base64 float32, one or three per strand: multipliers of the style's widths and `root_color`). Each authored strand is bound on load to its three nearest guide roots and follows their rotation and translation at the same arc length, so it is drawn exactly as authored at rest; clump, curl and frizz do not apply to it. `strands` (optional, ADR-1929) records how many render strands the layer had, so a component that binds the file cooks the same count; files without it fall back to the style's density. `rig` (optional, ADR-1931) holds an authored hair rig: `joints` (`position`, unit quaternion `rotation` as x, y, z, w, and `parent`, which must come earlier; groom space, bind pose), `chains_per_guide` (1 or 2), `falloff`, and `clips`. Each clip has a `name`, a `duration` in seconds, `loop`, and `keys`. Each key has a `time` (rising from 0 to the duration) and `rotations`: 4 floats per joint, relative to the bind pose, composed in the parent's posed frame. A Groom component with `rig` = `file` binds the joints to the file's guides and plays the clip named `rig_clip` (empty: the first) on its animation clock, slerping between keys. A looping clip blends from its last key back to its first. When the file binds to a bigger or smaller head, each chain moves with its nearest guide root.

A Groom component with `asset` set draws that `.vgroom` instead of growing hair from its style (ADR-1929). Each guide root moves to the nearest point of the component's head sphere or mesh surface and keeps its authored shape relative to the root; strands are cooked only within about two guide spacings of the roots, at the stored count times `density_scale`. `width_scale` and the colour fields still apply; `regions` is ignored, since every layer in the file is drawn. The runtime reloads the file when it changes on disk (ADR-1930). `gamut groom-import hair.abc --out assets/hair/hero.vgroom` converts an Alembic groom (ADR-1935): every ICurves object under any Xform hierarchy, with the Unreal groom attributes `groom_guide`, `groom_group_id`, `groom_width` and `groom_color` ([Epic](https://dev.epicgames.com/documentation/unreal-engine/using-alembic-for-grooms-in-unreal-engine)). Each object and group becomes a layer; the file's guide curves become guides, or one strand in 64 (`--strands-per-guide`, spread evenly over the roots) when it marks none, and the rest count as render strands. Units default to centimetres (`--scale 0.01`); linear, cubic B-spline (clamped at the ends), Catmull-Rom and Bezier curves are read. Later time samples of `P` become the layer's guide cache (ADR-2312), which the component plays on loop (`play_cache`, `cache_speed`, `cache_pin`); transforms use their first sample. The roots must be in the space of the surface the Groom draws on. The Hair panel's Import (ADR-1936) does the same into `assets/hair/<file>.vgroom` and points the selected Groom at it in one undo step; on the procedural head it moves the roots' fitted sphere to the head's centre and sets `head_radius` to its radius, so a groom exported with its character standing 1.5 m up lands on the scalp. On a mesh the roots stay in the file's space. Studio's "Save groom" writes hair grown on a character mesh as the viewport grew it, in mesh space at rest, so the file rebinds on that mesh (ADR-1934); it fails until the viewport has drawn the hair. A missing or unreadable file logs a warning and draws nothing; `gamut check` and export reject a `.vgroom` that does not parse.

## Performance

A full scalp (about 20 000 strands, 13 points each) deforms in about 21 ms single-threaded at -O2 on the CPU reference path. With ADR-0981 (head follow and grid hair friction on), 224 guides x 13 points step in 0.93 ms per frame and the full-scalp deform takes 17.5 ms (Release, `gamut_groom_tests`, 2-core x86-64 sandbox, GCC 15.2, single thread); the sag-free solve runs 360 such steps per layer at load, about 0.3 s. `deform_strands` processes 8 strands at a time in structure-of-arrays form so the per-point frame (two square roots and a division, most of the cost) vectorises across strands, and blends without per-weight branches: a 24 457-strand, 13-point scalp on 280 guides went from 21.2 ms to 10.6 ms single-threaded (Release -O3, same sandbox, `/tmp` benchmark of `deform_strands` over 20 frames), with positions within 1.5e-7 m of the scalar path. On devices with compute, the runtime expands render strands from the simulated guides on the GPU (`strand_deform.comp`) straight into the strand palette, so only guide points are uploaded each frame and `deform_strands` remains the reference and fallback path.

`gamut_bench_groom` tracks these costs on the default scalp (372 guides x 13 points, 24 457 strands): `groom/sim_step` (one 60 Hz step with the head swaying and the head sphere), `groom/sim_step_144hz` (one 144 Hz frame: 0.36 ms, where two substeps per frame used to cost 0.85 ms), `groom/deform_full`, `groom/deform_lod50` (half the strands, 6 segments) and `groom/cook_scalp`, each serial and on the job system. On the 2-core build machine (Release, GCC 15.2) the step went from 1.70 ms to 1.55 ms single-threaded when the substep stopped re-placing the rest pose on every constraint iteration and applied the local-shape rotation directly (Rodrigues) instead of building a quaternion per point, then to 1.10 ms (0.80 ms on two threads) when the substep began stepping 8 guides at a time in structure-of-arrays form, bit-identical to the one-guide-at-a-time loop (checked on all 4 380 steps the groom tests take), to 0.89 ms (0.65 ms on two threads) once the row loops actually vectorised, and to 0.83 ms (0.53 ms on two threads) when the hair-friction grid computed each point's cell and trilinear weights once for the splat and the gather and ran the gather on the job system: each is a small kernel over restrict-qualified rows (a store to the current row could otherwise alias the parent row), selects are replaced by exact 0/1 blends, the near-identity snap of the local-shape rotation is a clamp-based mask, and the groom module builds with `-fno-math-errno` so square roots carry no errno branch. Integration, the shape pulls, the length fix and the head-follow transform run 4 lanes per SSE instruction; every lane is tested against every collider at once and only lanes inside one take the scalar contact response, and degenerate lanes take the scalar fallbacks; full deform went from 13.4 ms to 9.9 ms serial (7.1 ms to 5.5 ms on two threads) when each strand began blending its three guides' knots once and interpolating the blend, one lerp per point instead of three (the same value up to rounding; the GPU shader still blends per point), and the cook takes 43 ms.

## Progress images

Dated comparisons against the MIMIC reference sheet (`tools/anatomy/benchmark/reference_sheet/reference_sheet.jpg`), newest last. Each one says what is still wrong, so the next session knows where to start.

- 2027-01-02, ADR-2660: strand ponytail, CPU review render (`GAMUT_GROOM_REVIEW=512 gamut_groom_tests -tc='*review*'`).
  ![strand ponytail vs reference](images/hair/2027-01-02_ponytail_strands_vs_reference.jpg)
  Sides and back are covered, with a dark scalp under them. Still wrong: the front hairline and temples are bare (the scalp mask stops high and has a blocky edge), the tie sits too high, frizz loops stand up at the crown, and the loose face-framing strands are too thin and grey.
  Later the same day: the fill grows a graded hairline 12 mm past the mask's edge, so the forehead and temples carry thinning hair in front (the card version stops hard there). The stair edge at the nape in the back view is the review's per-vertex scalp tint, not the hair; the engine's skin bake samples the mask exactly. The ponytail still rises like a fountain above the crown, from the MIMIC tie direction at `tie_height 0.8`, which the card version shares.
- 2027-01-02, ADR-2661: the same groom through the new look development renderer.
  ![far-hair raster vs look development render](images/hair/2027-01-02_lookdev_renderer_before_after.jpg)
  The hair now reads black with two highlights and shadows itself and the skin. What the better picture shows: the back hair hangs loose to the shoulders instead of being gathered into the tie, the tail rises like a fountain above the crown, frizz loops stand at the crown and the front hairline, and the top highlight is a broad grey band from strands running across the light.
- 2027-01-02, ADR-2663: procedural hairstyles. The ponytail is now combed taut to its band at the back of the head and the tail hangs behind it, against the card-lock tracer's fountain above the crown with loose back hair:
  ![card-lock ponytail vs grow_hairstyle ponytail](images/hair/2027-01-02_hairstyle_ponytail_before_after.jpg)
  All 24 presets, grown on the same bald replica head and rendered with the look development renderer:
  ![the 24 hairstyle presets](images/hair/2027-01-02_hairstyle_gallery.jpg)
  Partings, the bob and A-line cut lines, the buzz and crew cut, the bangs, the bun and the pigtails read as they should, and the afro is a full volume. Still wrong: curly hair leaves a few baby-hair squiggles on the forehead, coily hair reads more like a cap than springs, the mohawk is one spike rather than a fan, pigtails and wavy hair are too frizzy, and the undercut's top hangs over its clipped sides instead of being swept up.
- 2027-01-02, ADR-2665: the gallery moves to the default MIMIC design (the replica face read as uncanny), hair colour comes from melanin, and the face shield is wider. Before (top) and after (bottom):
  ![hairstyles before and after melanin colour](images/hair/2027-01-02_hairstyle_melanin_before_after.jpg)
  All 24 presets after:
  ![the 24 hairstyle presets, melanin colour](images/hair/2027-01-02_hairstyle_gallery_melanin.jpg)
  The old brown (0.03, 0.021, 0.015) turns into an almost grey absorption in the fibre shader, so every style looked ashy and flat; melanin brown absorbs blue about three times more than red, and the hair now has a warm body colour and a gold primary highlight, with black, blond and auburn presets. Still wrong: thin see-through strands at the hairline edge (the graded hairline grows full-length hairs there instead of short baby hairs), the shapes listed above, and curls that read as fuzz more than ringlets.
- 2027-01-02, ADR-2667: clean hairlines. The veil of thin strands over the forehead and temples came from crown hair combed forward in front of the whorl; it now goes to the sides and back, and the graded edge grows short baby hairs. Before (top) and after (bottom):
  ![hairline before and after](images/hair/2027-01-02_hairline_before_after.jpg)
  All 24 presets after:
  ![the 24 hairstyle presets, clean hairlines](images/hair/2027-01-02_hairstyle_gallery_hairline.jpg)
  The hair now reads as a dense mass framing the face, and the curly forehead squiggles are gone. Still wrong: the mohawk is one spike rather than a fan, coily hair is a cap, the undercut's top hangs over its sides, the pigtails are frizzy, and the high ponytail's tail is hidden behind the head from the front.
- 2027-01-02, ADR-2668: the mohawk is a fan crest that tapers toward the back, its clipped sides are a smooth buzz in their own unclumped layer instead of dark dots, and the undercut's top is swept back above its sides:
  ![mohawk and undercut before and after](images/hair/2027-01-02_mohawk_undercut_before_after.jpg)
  Still wrong: the clip line is stepped at the scalp mesh's vertices, the crest is straight bristles with no spikes or gel pieces, and the undercut's top is flat.
