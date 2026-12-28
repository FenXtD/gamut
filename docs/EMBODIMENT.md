# Embodiment: physically controlled characters and creatures (EXPERIMENTAL)

`engine/embody` (A.R.C. stage 3, [ADR-1311](TECHNOLOGY_DECISIONS.md), on the per-bone ragdoll control of ADR-1310) turns a Powered ragdoll
(ADR-0091) into a body that stands, balances, steps, falls with protective reactions, tires and
limps. It is **experimental**: the C++ API, the Embodied component and the Luau calls may change
(ADR-1321), there is no dedicated Studio panel yet, and the results below are measured regression baselines, not
claims of human-level realism.

## What it does today

| Capability | State | Evidence |
|---|---|---|
| Unaided standing on two legs | Works | 10 s standing test; plain Powered and Passive ragdolls collapse |
| Push recovery, feet in place (ankle + hip strategies) | Works | Push sweep below |
| Reactive stepping (capture point) | Works; widens the push envelope in every direction by 10-40 N s | Push sweep; requested-step test |
| One-way knees and elbows, anatomical hip ranges | Works for rigs whose bone axes put the hinge on either constraint axis | Knee test: 5 degrees of hyperextension against 22 with centred limits |
| Fall reactions (arms towards the fall, head tuck, relax, lie down) | Works | Fall test |
| Sensory delay (reflex latency) | Works | Latency test; sweep with and without it |
| Fatigue (three-compartment model) | Works, gameplay-scaled rates | Bounds, conservation and recovery test |
| Injury: weaker joints, antalgic weight shift, collapse | Works | Injury test: 7.3 cm shift towards the healthy leg |
| Morphology from skeleton layout (no bone names) | Works for the two test bodies | Humanoid: 2 legs, 2 arms, head. Quadruped: 4 legs, head, tail |
| Quadruped standing and pushes | Survives 90-200 N s on its back, partly by sliding | Quadruped test (50 N s); quadruped push sweep |
| Embodied component, saved with the scene, running in Play and the player | Works | Component and scene-bound system tests |
| Luau: state, hits, injuries, healing, requested steps | Works | Script embodiment test |
| Walking, running, turning, getting up by itself | Not yet | |

## Using it

Add a Ragdoll to a skeleton root, then add **Embodied** (Physics 3D) to the same entity. In Play
the ragdoll is switched to Powered and a controller keeps it standing; species picks the human or
quadruped profile, and the other fields override latency, stepping, head protection, fatigue and
healing. From Luau:

```lua
local body = scene.find("Guard")
local st = body:embody_state()          -- strategy, margin, centre of mass, steps, falls ...
body:embody_hit(scene.find("Chest"), vector.create(0, 0, -40))
body:embody_injure(scene.find("LowerLeg.L"), 0.6) -- limps towards the other leg
```

From C++, `embody::add_embody_systems(sim, embodiment)` after the physics systems does the same;
controllers can still be added by hand with `Embodiment::add`.

## Architecture

The physics module stays the foundation. Jolt already simulates the ragdoll (swing-twist
constraints, motors, stabilised masses), so the study found no evidence that a new solver was
needed; Box2D has no ragdoll and 2D characters are out of scope. The physics module gained a
narrow per-bone API instead:

- `PhysicsWorld::ragdoll_bones(root)`: pivot, rotation, centre of mass, velocities, mass, axis,
  length, radius and the current motor target of every bone.
- `set_ragdoll_bone_drive(root, bone, {offset, stiffness, strength, gravity})`: a rotation offset
  applied on top of the animated target, a tone (stiffness scale; damping follows its square
  root), a strength (torque-limit scale) and a gravity-compensation scale.
- `add_ragdoll_joint_torque(root, bone, torque)`: an internal torque (the child gets `+torque`,
  the parent `-torque`), so control never adds external momentum.
- `RagdollBone::behind`: shape extent behind the joint (a heel), and leaf bones aim at their end
  joint (a foot runs from ankle to toe instead of continuing the shin).

The embody module is one controller per body, layered lowest first:

1. **Morphology** (`analyse_morphology`): classifies limbs from their rest layout relative to
   `up` and `front`: support limbs end near the ground, reaching limbs hang sideways, the head is
   the highest free centre-line limb, a tail points backwards. Humans, quadrupeds and invented
   creatures share one controller.
2. **Perception**: centre of mass, extrapolated centre of mass (XCoM, Hof 2005), support polygon
   (convex hull of raycast ground probes at each foot's corners) and stability margin, read
   through a delay ring buffer (90 ms for the human profile, Horak & Nashner 1986).
3. **Balance**: a strategy ladder chosen from the margin: ankle, then hip (trunk lean), then step,
   then fall. A virtual force on the centre of mass is mapped to stance-leg joint torques by
   Jacobian transpose (Coros et al. 2010); trunk orientation is held in the world frame through
   the stance hips (SIMBICON, Yin et al. 2007); steps land beyond the XCoM (capture point,
   Pratt et al. 2006) through two-bone IK on a smoothstep path.
4. **Muscles**: per-joint strength from fatigue (Xia & Frey-Law 2008) and injury; injury also
   lowers tone and the balance target moves towards stronger legs.
5. **Instincts** (`Profile`): creature-specific capabilities and reactions: reflex latency,
   gains, step limits, fall tone, arms protecting the head, head tuck, leg bracing. `human_profile`
   and `quadruped_profile` are the two built in.

What is distinct from Euphoria-style systems: control is expressed only as internal joint
torques and drive offsets on the engine's existing ragdoll, the body plan is inferred from
geometry rather than authored per character, perception is delayed explicitly, and fatigue and
injury feed the same strength channel the balance controller uses, so a tired or hurt body
balances worse for physical reasons instead of playing a "hurt" animation.

## Measured results

Hardware: 2-core Linux sandbox, 7 GB RAM, Ubuntu 26.04, GCC 15.2.

### Push recovery

Largest chest impulse (N s, in 10 N s steps, a 70 kg humanoid after 1 s of standing) after which
the head is still above 1.3 m 3 s later. Reproduce with
`GAMUT_EMBODY_SWEEP=1 gamut_embody_tests -tc="*push sweep*"` (Debug build, deterministic):

| Body | Forward | Backward | Left | Right |
|---|---|---|---|---|
| Passive ragdoll | 0 (cannot stand) | 0 | 0 | 0 |
| Powered ragdoll, no controller | 0 (cannot stand) | 0 | 0 | 0 |
| Embodied, default (stepping on, 90 ms delay) | 90 | 120 | 100 | 110 |
| Embodied, stepping off | 70 | 80 | 90 | 90 |
| Embodied, no sensory delay | 160 | 160 | 140 | 140 |

History of the default row: 70 / 70 / 80 / 70 with ADR-1311's locked knees, 80 / 130 / 70 / 80
after ADR-1322 (one-way knees), the table's values after ADR-1323 (load-shared stance forces,
vertical damping, anatomical hips).

Findings: the 90 ms biological delay costs 30-70 N s of robustness, and stepping now adds
10-40 N s over feet-in-place balance in every direction. Two causes held sideways stepping back
(ADR-1323): the balance force was shared equally between the feet, so the unloaded trailing
foot slid 70 cm under the body and knocked the stance foot away, and a lunging leg straightening
under its drives launched the body (hips 38 cm up, feet off the floor). Before ADR-1311's
tuning, stepping at a 1 cm margin cut
survival to 10-30 N s, and the swing foot overshot a requested 25 cm step by 19 cm (5 cm after
the swing target was moved along a smoothstep path).

A 70 N s push on the 6 kg chest changes the whole body's momentum by about 1 m/s. Published human
data are not directly comparable (they use waist pulls or treadmill perturbations), so no
human-equivalence claim is made.

### Quadruped

Largest impulse on the back (N s, 10 N s steps) of the 30 kg test quadruped after 2 s of
standing, with the back still above 0.4 m 3 s later. Reproduce with
`GAMUT_EMBODY_SWEEP_QUAD=1 gamut_embody_tests -tc="*quadruped push sweep*"` (Debug):

| Body | Forward | Backward | Left | Right |
|---|---|---|---|---|
| Passive ragdoll | 0 | 0 | 0 | 0 |
| Embodied | 200 (3.2 m, 5 steps) | 140 (1.1 m, 1 step) | 90 (0.6 m, 3 steps) | 100 (0.9 m, 3 steps) |
| Embodied, rig limb axes swapped (before ADR-1324) | 100 | 180 | 80 | 90 |

The criterion only asks that the body is still up. With four feet down it often skids across the
floor rather than stepping, so these numbers are not a measure of a natural recovery.

### Cost

Release build, `gamut_bench_embody` (`benchmarks/embody_bench.cpp`), p50 per fixed 1/60 s tick:

| Humanoids (16 bones) | Controller only | Controller + Jolt step | Powered ragdolls, no controller |
|---|---|---|---|
| 1 | 6.2 µs | 48 µs | 43 µs |
| 8 | 55 µs (6.9 µs each) | 0.36 ms | 0.32 ms |
| 32 | 0.23 ms (7.2 µs each) | 1.45 ms | 1.29 ms |

The controller is about a seventh of the physics cost of the ragdoll it drives and allocates
nothing per tick. Controllers run one after another on one thread; physics is the bottleneck, so
large crowds need ragdoll LOD (kinematic far away) rather than a faster controller. A Debug build
is about 15 times slower (80-110 µs per controller update).

## Research notes

The design draws on these sources:

- NaturalMotion Euphoria / Dynamic Motion Synthesis: active ragdolls driven by behaviours on a
  physics simulation ([CGW, 2007](https://www.cgw.com/Publications/CGW/2007/Volume-30-Issue-6-June-2007-/Mind-Expansion.aspx),
  [Danny Chapman's notes](https://rowlhouse.co.uk/work/euphoria/),
  [Wikipedia](https://en.wikipedia.org/wiki/Euphoria_(software)),
  [GamesIndustry.biz](https://www.gamesindustry.biz/naturalmotion-integrates-ageia-physx-technology-into-next-generation-backbreaker-video-game)).
- SIMBICON, world-frame torso control and swing-hip feedback ([Yin et al. 2007](https://www.cs.ubc.ca/~van/papers/2007-siggraph-simbicon.pdf)).
- Generalized biped walking control, virtual forces by Jacobian transpose ([Coros et al. 2010](https://www.cs.ubc.ca/~van/papers/2010-TOG-gbwc/paper.pdf)).
- Extrapolated centre of mass and margin of stability ([Hof 2005](https://pubmed.ncbi.nlm.nih.gov/15519333/)).
- Capture point ([Pratt et al. 2006](https://www.cs.cmu.edu/~cga/legs/Pratt_Goswami_Humanoids2006.pdf)).
- Ankle and hip postural strategies ([Horak & Nashner 1986](https://pubmed.ncbi.nlm.nih.gov/3734861/)); postural response latency ([review](https://pmc.ncbi.nlm.nih.gov/articles/PMC2832047/)).
- Three-compartment muscle fatigue ([Xia & Frey-Law 2008](https://pubmed.ncbi.nlm.nih.gov/18789445/), [equations](https://pmc.ncbi.nlm.nih.gov/articles/PMC4681880/)).
- Stable PD control ([Tan, Liu & Turk 2011](https://faculty.cc.gatech.edu/~turk/my_papers/stable_pd.pdf)); Jolt's motors already integrate implicitly, so it was not reimplemented.
- Learned controllers: [DReCon 2019](https://www.theorangeduck.com/media/uploads/other_stuff/DReCon.pdf), [DeepMimic 2018](https://arxiv.org/pdf/1804.02717). Not used yet: they need training infrastructure and per-character policies; the hand-built controller is the baseline they would have to beat.
- Muscle-based bipeds ([Geijtenbeek et al. 2013](https://www.cs.ubc.ca/~van/papers/2013-TOG-MuscleBasedBipeds/2013-TOG-MuscleBasedBipeds.pdf)): Hill-type muscles are a later step; joint-level strength and fatigue come first.
- Engine practice: [Unreal Physics Control](https://dev.epicgames.com/documentation/unreal-engine/API/Plugins/PhysicsControl/UPhysicsControlComponent) exposes per-bone drive targets and strengths, the same layer as the new physics API.

## Limitations

See the Embodiment row of [KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md). The main ones: no
locomotion yet, the quadruped recovers partly by sliding instead of a gait, spine, shoulder and ankle limits
are symmetric, the ground friction used for force sharing is a constant 0.8, and fatigue rates
are scaled for gameplay rather than taken from physiology.

## Next steps

1. Friction read from the ground contact instead of a constant, and crossover steps.
2. Walking from the same ladder (SIMBICON-style gait cycle with balance feedback).
3. Muscle-like torque-angle curves.
4. Viewport drawing of the support polygon and XCoM (the Embodiment panel, ADR-1444, shows the
   strategy, margin and joint strengths as numbers).
5. Self-righting for any morphology: the self-driven get-up (`get_up_after`, ADR-1448) blends a
   kinematic ragdoll to its animation rather than pushing itself up with its limbs.
