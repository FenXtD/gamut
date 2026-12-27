# Gamut Characters: the starter mannequins and the character pipeline

Mannequin M is the crash-test dummy of the engine: every humanoid feature gets tried on him first.
He has never complained.

The 3D and multiplayer templates ship one starter character, **Mannequin M** (`mannequin_m`).
It carries the 60-joint skeleton layout, the clip library, the animation controller and the
gameplay scripts every Gamut humanoid shares. Mannequin F was retired (ADR-0689): MIMIC
(docs/MIMIC.md) is the way to make a feminine or any other body. Any humanoid that passes
`gamut character-check` can replace them.

## Basic mannequins

One plain mannequin, **Mannequin M** (`mannequin_m`, 1.80 m): a smooth light-grey shell with graphite joint rings at the neck, shoulders, elbows,
wrists, waist, knees and ankles, knuckle grooves, a featureless head and an orange V on the chest.
Use them for blockouts, previs, crowds and low-end targets.

| | Mannequin M |
|---|---|
| Model | `assets/models/characters/gamut_mannequin_m.glb` |
| Stable UUID | `d3c0dd7a-09e5-4bf7-b5e0-590c03cb3d60` |
| Triangles | 24,436 |
| GLB size | 2.83 MB |

It is one skinned primitive with one material (`<Name>_Shell`, 1024² base colour, normal and ORM).
It has the 60-joint skeleton, eight sockets and 41 clips, so every animation,
script and ragdoll setup works on it unchanged. It has no head variants and no face blend
shapes (the face clips only move the jaw). Build it with `tools/characters/basic.py`
(about 4 minutes, writes `mannequins.build.json`).

It stands on Y = 0, faces +Z with their left on +X, and is authored in the A-pose the earlier
characters used (arms 40 degrees from vertical), so existing clips and ragdoll setups line up.

## Skeleton

60 joints, identical names, order and hierarchy in both characters (the bind poses differ, one
per skeleton profile):

- Joints 0-20 are the original 21-joint humanoid, in the original order: `Hips, Spine, Chest,
  Neck, Head, Shoulder.L, UpperArm.L, LowerArm.L, Hand.L, Shoulder.R, ... Hand.R, UpperLeg.L,
  LowerLeg.L, Foot.L, Toe.L, UpperLeg.R, ... Toe.R` (`project::kCharacterCoreJointCount`). Scripts,
  ragdoll maps, foot IK and retargeting written for that layout keep working.
- Per side: `UpperArmTwist`, `LowerArmTwist`, `UpperLegTwist` (twist joints that take part of the
  roll so forearms and thighs do not candy-wrap), and `Thumb1-3`, `Index1-3`, `Middle1-3`,
  `Ring1-3`, `Pinky1-3`.
- `Jaw`, `Eye.L`, `Eye.R`.

Skin weights come from MakeHuman's 163-bone reference weights, collapsed onto this layout and
limited to four influences (stored as normalised bytes); every armour vertex keeps the weights of
the body vertex it was grown from, so plates follow the body they cover. The helmet, visor
and ear pods are rigid on `Head`; `Jaw` and `Eye.L/R` remain for retargeting and attachments. Clips store rotations plus the Hips
translation, so one clip drives both profiles.

Extra bones (facial, toes, roll, IK targets and poles, secondary motion, equipment) are added with
a skeleton migration rather than by changing the GLBs (docs/ANIMATION.md, "Extending skeletons";
ADR-0206). Adding 19 such bones to Mannequin M leaves every existing joint index, socket and clip in
place and moves no vertex of any of the 41 clips by more than 0.001 mm, and the extended model
still passes character validation.

## Sockets

Attachment points are named child nodes. Their frames follow one convention so equipment
authored for one character fits the other:

| Node | Parent | Frame |
|---|---|---|
| `Socket.Root` | `Rig` | ground, character facing |
| `Socket.Head` | Head | top of the helmet, character facing (hats, crests, antennae) |
| `Socket.Face` | Head | 3 cm in front of the eyes (visors, glasses) |
| `Socket.Back` | Chest | 2 cm behind the back plate (backpacks, weapons) |
| `Socket.Hand.L`, `Socket.Hand.R` | Hand.L / Hand.R | grip centre; +Y along the fingers, +Z out of the palm |
| `Socket.Hip.L`, `Socket.Hip.R` | Hips | outside of each hip (holsters, pouches) |

Attach something with `character:attach(item, "Socket.Hand.R")` in Luau (it snaps the item to the
socket and returns the socket node, or `nil` when the character has no such socket; pass `true` as
a third argument to keep the item's world placement), `Scene::attach_to_socket` in C++, or by
dragging an entity onto the node in the Hierarchy. `entity:find_descendant(name)` finds any nested
node; `find_child` only looks at direct children, and sockets sit inside the skeleton.

## Clips and controller

The library has 41 clips sampled at 30 fps, generated from parametric gait and pose code
in `tools/characters/anim.py`. The original seven keep their names, lengths and phases:

| Clip | Length | Loop |
|---|---|---|
| Idle | 4.0 s | yes, breathing, a head glance, blinks |
| Walk | 0.8 s | yes |
| Run | 0.55 s | yes, phase-synced with Walk |
| Jump | 0.6 s | one-shot |
| Fall | 0.8 s | yes |
| Land | 0.4 s | one-shot |
| Interact | 0.9 s | one-shot hand reach |

Added: `Idle_Look`, `Idle_Shift`; strafes and backpedals `Walk_Back/Left/Right`,
`Run_Back/Left/Right`; `Sprint`; transitions `Walk_Start/Stop`, `Run_Start/Stop`,
`Turn_Left_90`, `Turn_Right_90`, `Land_Hard`; crouch `Crouch_Idle`, `Crouch_Walk(_Back/_Left/_Right)`,
`Crouch_Enter/Exit`; actions `Pickup`, `Wave`, `Point`, `Aim`; hand poses `Grip_L`, `Grip_R`; and
facial clips `Face_Blink`, `Face_Talk`, `Face_Smile`, `Face_Frown`, `Face_Surprise` (blend-shape
and jaw/eye channels only, for an upper or face layer; on the mannequins they animate the face
display, `jawOpen` following the jaw angle). The GLB's `extras.gamut.clips` lists each
clip with its length, loop flag and layer.

`assets/anim/characters/gamut_locomotion.vanim` drives both characters. Parameters: `speed`
(m/s), `grounded` (default true), triggers `jump` and `interact`, and the int `expression` for the
`Face` layer (ADR-0222).

- `Locomotion`: 1D blend of Idle (0), Walk (2.5) and Run (5).
- `jump` from Locomotion, Land or Interact enters `Jump`; after it, `Fall` loops while airborne.
- Leaving the ground without jumping also enters `Fall`.
- Touching down enters `Land`, which returns to `Locomotion`.
- `interact` (E / gamepad West in the templates) plays `Interact` and returns to `Locomotion`.
- The `Face` layer plays the facial clips over every base state: `expression` 0 `Face_Blink`
  (neutral, the default), 1 `Face_Talk`, 2 `Face_Smile`, 3 `Face_Frown`, 4 `Face_Surprise`, each
  cross-faded over 0.25 s. They animate only the face display (and the jaw and eye joints), so the
  body keeps the locomotion pose: `entity:set_anim_param("expression", 2)` smiles while running.

## Equipment

The mannequins carry no separate equipment nodes (the human pilots' boots, gloves, belt and
backpack of ADR-0179 are gone; the boots and hand plates are part of the armour). Gear attaches
through the [sockets](#sockets); `Socket.Back` sits behind the back plate, clear of the back core.
To hide armour in a script, untick Visible on `<Name>_Body[1]` (the Armor primitive) or call
`set_visible(false)` on it.

Measured on both characters (ADR-0222, `gamut_asset_tests -tc="character equipment*"`): over
369 poses of all 41 clips, the distance from each of the seven body sockets to the skinned surface
that carries it changes by at most 2.3 mm (`Socket.Hip.L` in `Crouch_Walk_Left`), so worn and held
props stay on the deforming armour; a prop attached with `attach_to_socket` follows its socket
exactly every frame, also when skeleton LOD has eased the fingers out. In the runtime renderer a
prop in `Socket.Hand.R` is drawn where the GPU-skinned hand puts it in every pose of `Run`.

## LODs and budgets

The mannequin is about 24k triangles in one skinned primitive. The importer generates coarser
LODs with meshoptimizer (`ModelImportSettings::lods`), and per-cascade shadow LOD applies as for
any model. Templates scale the character to the gameplay capsule (player 1.45 m) uniformly
(the companion is a smaller Mannequin M).

## How they are made

```
python3 -m pip install numpy scipy pillow
python3 tools/characters/test_pipeline.py
python3 tools/characters/basic.py --out engine/project/data/characters
```

The GLBs under `engine/project/data/characters` are embedded into the engine at build time
(`cmake/EmbedBinary.cmake`, assembler `.incbin` on GCC/Clang, byte arrays on MSVC) and written
into new projects by the templates.

## Validation

- `tools/characters/test_pipeline.py`: subdivision operator, tangent handedness, quaternions,
  quantised sparse morphs and byte weights, the skeleton layout's backward compatibility and the
  clip library's original durations.
- `gamut_asset_tests` "starter characters" cases: zero importer warnings, one textured material,
  60 joints with the original 21 first, the per-character height, the original seven clips with
  their lengths, every socket under its parent, and the shared controller driving Idle, Walk,
  Jump, Fall, Land and Interact on the imported model.
- `gamut_asset_tests` "character validation": both starters pass `project::validate_character`
  with no errors or warnings; a renamed core joint, reordered skin joints, a missing socket, a
  missing controller clip and centimetre units are each reported.

### Validating a character

`gamut character-check <model>` imports a `.glb`, `.gltf` or `.fbx` (or `mannequin_m`, the
embedded starter) and checks that it can replace a starter character without script, controller
or template changes:

- errors: no skin; a core joint missing, out of the original order or under the wrong parent; a
  socket missing; one of the controller clips (Idle, Walk, Run, Jump, Fall, Land, Interact)
  missing or empty; weights pointing outside the skin; a bind-pose height outside 1.2-2.4 m
  (usually centimetre units or a Z-up export);
- warnings: a joint count other than 60 (`--any-joints` silences it), a socket under an
  unexpected parent, unskinned meshes, weights that do not sum to 1, feet off the ground, more
  than 20k triangles without LODs, materials without a base colour texture or normal map, and
  importer warnings.

It prints a summary line, one line per issue and `OK` or `FAILED` (exit code 1 on errors, or on
any issue with `--strict`); `--json` prints the same report as JSON for CI. The checks are
`project::validate_character` in `engine/project/src/character_validate.cpp`.

## Head variants

Imported characters may carry a helmet set and a bare-head set as separate primitives in the
`project::kCharacter*Mesh` order; `project::set_character_helmet(scene, root, on)` toggles them
per instance and `project::character_helmet(scene, root)` reads the state. The starter mannequins
have no head variants.

## Custom bodies (Gamut Anatomy)

`gamut body` makes a new skinned body on the same skeleton, UVs and clip library as the mannequins (ADR-0600):

```sh
gamut body --list                                        # presets and sliders
gamut body --preset athletic_female --out runner.glb
gamut body --preset heavy --set waist=0.2,neck_width=0.4 --height 181 --out guard.glb
gamut body body.txt --out hero.glb                       # one "id value" per line, "preset <id>" allowed
```

Sliders are grouped like Humanoit's body panel: Body (height in cm, sex 0 = female to 1 = male, frame, fullness, muscle), Torso (shoulders, chest, bust, waist, belly, hips, seat, torso depth and length), Legs (leg and thigh length, thighs, knees, calves, ankles, foot length and width), Arms (arm length, upper arms, forearms, wrists, hand size, finger length) Head (neck length and width, head size and width, jaw) and Face (see [Face](#face)). All but height and sex run from -1 to 1, where 0 is average. Presets: average_male, average_female, athletic_male, athletic_female, heavy, curvy, slender, stocky, heroic, stylised.

Every body is the embedded template deformed through its skin weights, so it keeps the template's topology, UVs and weights. A body takes about 4 ms to generate, and the result passes `gamut character-check`. From C++, call `gamut::anatomy::generate(params)` and `write_glb(body, name, clips_from, colour)`.

To use a body in a game without opening Studio, put the GLB in a project and make a prefab of it with `gamut prefab` (ADR-1347). The prefab is what dropping the model into a scene and choosing Create Prefab makes. `--character` sets the body up like a starter character (Idle clip, natural eyes and facial expressions), so scripts can call `set_emotion`, `react` and `set_gaze` on an instance:

```sh
gamut body --preset athletic_female --name Announcer --out mygame/assets/models/announcer.glb
gamut prefab mygame assets/models/announcer.glb --out assets/prefabs/announcer.vprefab --character
```

`--name` names the root entity and `--clip` picks the clip the Animator plays. The Robot Arena sample's announcer is made this way.

### Poses

Every body also carries seven pose presets as clips (ADR-0603): `Pose_APose` (the rest pose), `Pose_TPose`, `Pose_Relaxed`, `Pose_Contrapposto`, `Pose_Stride`, `Pose_Squat` and `Pose_Reach`. Each pose is a few rotations about axes of the rest pose (Y up, +Z forward), so it fits every body. The hips are then moved so the lowest foot joint stays at floor height and the feet stay where they stood. `gamut body --pose squat --out squat.glb` also writes the pose into the joint nodes, so viewers that do not play animations show it (the bind pose stays the rest pose). `--no-poses` leaves the clips out. In Studio, the Character Creator's Pose card picks the pose that is shown. From C++, `anatomy::pose(skeleton, "stride")` returns the local joint transforms.

### Face

Bodies have a sculpted face (ADR-0606): eye sockets, a brow ridge, a nose with its wings, cheekbones, lips, a chin and temples, built as smooth fields over the head's front, so every body gets them. The Face slider group shapes them: `nose_length`, `nose_width`, `nose_bridge`, `brow_ridge`, `cheekbones`, `eye_depth`, `lip_fullness`, `mouth_width` and `chin`, each from -1 to 1 like the other sliders.

Each saved body also carries 43 face expression shapes as glTF morph targets with ARKit names, so the Face layer, eye blinks and lip-sync drive them like any ARKit rig. The set covers the brows, cheeks, eye squint, wide and blink, the jaw (`jawOpen`, `jawForward`, `jawLeft`, `jawRight`), every mouth shape and the nose sneer. Left means the character's left. The template has no eyeballs, lids, mouth opening or tongue, so the eye-look shapes and `tongueOut` (ADR-0617) are written empty and left out of the file, a blink fills the eye socket and `jawOpen` lowers the jaw without parting the lips. From C++, `anatomy::expressions(body)` returns the shapes, `apply_expressions` applies weights on the CPU and `expression_weights("smile")` gives a named mix (neutral, smile, open, surprise, frown, angry, pucker, blink, puff). `write_glb(..., face_shapes = false)` leaves them out, saving about 400 KB.

From the command line, `gamut body --expression smile` (any preset from `gamut body --list`) or `--expression jawOpen=0.4,mouthSmileLeft=1` (ARKit shape names, weights 0 to 1) saves that mix as the mesh's default weights, so viewers without animation show it; the shapes stay in the file at full range. `--no-face` leaves the shapes out (about 400 KB smaller).

### Live preview

The Character Creator's Preview card, at the top of the panel, shows the body being edited in 3D. It is rendered with the engine's own renderer into a 384×512 image, with a key light and shadows, the scene's environment and a floor disc. Drag the image to orbit and use the mouse wheel to zoom. Front, Side, Back, 3/4 and Face jump to fixed views (zooming in moves the aim up to the face), Clay shows the body in neutral grey instead of the chosen skin, and Expression previews a named mix of the face shapes. The preview follows the sliders, presets and the shown pose. It renders again only when something changes, so an idle panel costs nothing. The pose is applied by CPU skinning (`anatomy::skin(body, pose)`, linear blend, about 0.5 ms per body). `gamut_editor <project> --show character-creator` opens Studio with the panel shown; `GAMUT_CREATOR_PREVIEW=face,smile` starts the preview on a view and an expression, for screenshots.

### MIMIC Human

`gamut::anatomy::mimic::generate` makes a second kind of body (ADR-0610): a scan-derived human from
Meta's Momentum Human Rig with a sculpted face, eyelids and a mouth cavity, 45 identity components
and 72 FACS expression shapes. It is rigged on the same 60-joint skeleton, in the same A-pose, so
every clip, pose preset, socket and `write_glb` option above works on it, and `expressions(body)`
returns all 52 ARKit-named shapes, including eye-look and `tongueOut` (ADR-0617). It is not yet in
the Character Creator. See [MIMIC](MIMIC.md) for the API, the bake and its
verification.

## Choosing a character

- CLI: `gamut new MyGame --template 3d --character mannequin_m` (`mannequin_m` or `none`). The
  companion is a smaller Mannequin M.
- Studio: Add > Characters (or the command palette's "Entity: Add Mannequin M") adds it at the
  camera focus; Ragdoll Lab adds two as ragdolls ("Limp Mannequin" and "Powered Mannequin").
- `none` keeps the capsule body and writes no character files.

## Licensing and provenance

The mannequins' body proportions are fitted from MakeHuman's CC0 1.0 asset library
(`third_party/makehuman`). The MakeHuman application code (AGPL-3.0) is not used or included.
The mannequin geometry, materials, textures, sockets, clips and the pipeline are original Gamut
work, Apache-2.0. MakeHuman data is kept only as an optional import/export interchange path; it
is not the internal contract of Gamut's own character system.
