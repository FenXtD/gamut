# Digital Humans and Character Fidelity

Believable humans are the hardest thing a real-time engine can attempt, and this page is the
long-term plan for getting there. It is ambitious on purpose. The status lines tell you how far
along each part is.

Status: active, and one of the largest pieces of work in the engine. The framework is called **Gamut MIMIC**.

Gamut's direction includes photorealistic characters that remain convincing in motion, conversation, close-ups, changing light, and player interaction. Getting there takes a whole character-technology programme. We study published techniques (including the talks about RE ENGINE's characters) and build our own system around Gamut's renderer, asset pipeline, Studio and hardware targets. Nothing proprietary gets copied.

## Gamut MIMIC

**MIMIC** is the umbrella name for Gamut's complete digital-human technology: character appearance, grooming, facial performance, eyes, animation, behaviour, and the authoring/runtime tools that connect them. It covers far more than a character creator. Keep the public-facing name consistent as **Gamut MIMIC**; subsystem names may use clear descriptive labels such as Hair/Groom, Face, Eyes, Motion, and Behaviour. Do not introduce competing branded names for individual subsystems without a deliberate naming decision.

## Existing Gamut foundations

The current codebase already provides useful building blocks:

- Skeletal animation, animation controllers, cross-fades, layered animation, IK, retargeting, spring bones, and skeleton-detail LOD.
- glTF morph-target import, animation of morph weights, runtime morph-weight components, corrective shapes, and GPU-path support. The current runtime deforms morph targets on the CPU and uploads/updates a vertex variant, so this path needs profiling and likely architectural work for dense facial rigs.
- Dual-quaternion skinning and skin-deformation diagnostics.
- A lip-sync pipeline with English text-to-phoneme conversion, viseme coarticulation, voice-envelope analysis, and ARKit-style / Oculus-style mouth target mapping.
- Dialogue assets and runtime events that can drive a character's spoken lines and simple expressions.
- PBR materials with subsurface-scattering support, but no screen-space skin diffusion pass is currently listed in the known limitations.

These are foundations, not a finished digital-human solution. A generic morph target named `Blink` in a test demonstrates the morph system; it is not a production blink, eyelid, or eye-behaviour system.

## Required workstreams

### 1. Strand-based hair and groom pipeline

**Progress (2026-12-18):** audit done (no strand code existed; hair is ADR-0232 cards). Groom foundation landed as `engine/groom` ([GROOM.md](GROOM.md)), guide simulation and strand rendering with hair shading. Scene integration, LOD fallbacks, Studio and validation are open.

**Immediate engineering priority for Gamut MIMIC.** Build one reusable, first-class grooming system rather than treating hair as an ordinary static mesh or implementing separate one-off effects. The same groom representation, authoring pipeline, rendering technology, and quality controls must support scalp hair, eyebrows, eyelashes, moustaches, beards, sideburns, and body hair (including fine/short hair where appropriate). These are different groom regions and presets over a shared system, not unrelated features.

- Define an artist-authored groom/strand asset workflow, including import, validation, preview, editing metadata, and reproducible cooking.
- Support strand guides, clumps, interpolation, density controls, root attachment, scalp masks, length, width, colour variation, and groom LOD generation.
- Develop strand rendering with stable anti-aliasing, depth integration, shadows, transparency handling, and a hair-specific lighting model. Investigate multi-scattering and light transmission so dense hair does not look like plastic wire.
- Develop controllable simulation for guide strands or bundles, with inertia, gravity, wind, damping, collisions, attachment constraints, and interaction with head/body movement. Do not assume every rendered strand must be independently simulated.
- Add screen-space/projected-size adaptive segmentation and density/quality controls, so close-up strands receive detail while distant hair becomes cheaper.
- Support fallback representations such as cards or simplified clumps on lower hardware, with stable transitions and matching visual intent.
- Expose artist controls and profiling in Studio. Make it possible to diagnose bad grooms, excessive simulation cost, clipping, and unstable motion.

### 2. Complete facial rig and deformation

- Establish a documented facial-rig contract for imported characters: naming, coordinate conventions, neutral pose, joint hierarchy, morph target naming, ranges, and validation.
- Support a broad facial action set, including brow movement, eyelids, cheeks, nose, lips, jaw, mouth corners, nasolabial regions, and chin. Provide an ARKit-compatible mapping profile where appropriate, without requiring every character to use the same rig.
- Improve morph-target evaluation and blending, including layered animation, additive expressions, corrective shapes, and deterministic conflict resolution between base animation, dialogue, lip sync, and gameplay reactions.
- Add pose-space and joint-driven corrective deformation for expressions and difficult facial poses. Avoid relying on a small set of isolated smile/frown shapes.
- Provide facial-rig preview, pose libraries, weight inspection, retargeting/validation, and authoring workflows in Studio.
- Profile dense facial rigs. Avoid unnecessary full-mesh CPU deformation and repeated GPU uploads where a more efficient GPU or compute path is appropriate.

### 3. Eyes, eyelids, blinking, and gaze

Treat the eyes as a complete animated and rendered subsystem.

Progress: the `Eyes` component ([ANIMATION.md](ANIMATION.md#eyes)) covers the blink controller (irregular, partial, double and gaze-linked blinks), saccades with micro-saccades and smooth pursuit, independent eye aim with convergence, head-eye coordination, lids that follow vertical gaze and conversation gaze. It fades out with skeleton LOD. Open: lid deformation that wraps the eyeball, eye materials, and attention and avoidance rules.

- Natural blink controller: irregular timing, varied blink duration, partial blinks, double blinks, gaze-linked blinks, and authored overrides. Avoid a perfectly periodic timer.
- Eyelid deformation must follow the eyeball and gaze direction, including upper/lower lid movement, eye closure, blink compression, and plausible contact at closure.
- Eye aim: independent left/right eye targets, convergence, focus distance, smooth saccades, pursuit, gaze shifts, and head/eye coordination.
- Behavioural gaze: characters should look toward speakers, points of interest, moving objects, and the player when appropriate, with configurable attention and avoidance rules.
- Eye rendering and materials: cornea, iris, pupil, sclera, wet line, tear meniscus, reflections, refraction/transmission where feasible, and correct shading under the scene's lighting.
- Ensure eye movement and eyelid animation remain coherent with facial expressions, dialogue, emotion, and animation LOD.

### 4. Expressive facial performance and reactions

Progress: the `Expression` component ([ANIMATION.md](ANIMATION.md#expression)) adds 17 FACS-based emotion profiles over brows, eyes, cheeks, nose, mouth, head pose and gaze, weighted mixes, asymmetry, breathing-linked idle motion and micro expressions, and reactions (nod, shake, brow flash, think, hesitate, wince, laugh, gasp, listen). Expression, Eyes and lip sync share one face-channel resolver with a fixed order, and lip sync keeps part of the emotion's mouth. Conversations drive it from line emotions. Studio: the Face panel sets emotions and mixes, plays reactions and lines and previews the face live while editing; strand hair has the Hair panel. Open: authored pose libraries and expression tracks and animation-event control.

- Build an expression layer that can combine authored poses, animation clips, morph targets, procedural controls, and gameplay-driven signals.
- Support subtle idle motion and micro-behaviours: small gaze shifts, blinks, asymmetry, breathing-linked facial movement, listening responses, and restrained expression changes.
- Build emotion profiles that affect brows, eyes, cheeks, mouth, head pose, gaze, and timing, not merely one Animator parameter or a single mouth shape.
- Add reactions for conversation states: listening, thinking, hesitation, recognition, confusion, discomfort, amusement, and emotional transitions.
- Blend speech animation with emotion and non-verbal facial motion without the systems fighting over the same channels.
- Allow animation events, dialogue tags, gameplay state, and scripting to request or influence expressions with predictable priorities and blend rules.

### 5. Skin, face, and character material quality

- Improve skin shading beyond a material-level subsurface factor: evaluate a scalable screen-space diffusion or other suitable subsurface solution, thickness/curvature inputs, and stable temporal behaviour.
- Support high-quality roughness, pores, fine normal detail, oil/sweat variation, freckles, scars, wrinkles, and age-related material variation through a predictable material workflow.
- Add dedicated eye, teeth, tongue, lip, and hair shading models or well-defined material profiles where generic PBR is insufficient.
- Ensure face shading behaves correctly under direct light, indirect light, shadows, reflections, and different exposure levels.
- Make quality tiers explicit and testable; expensive effects must degrade gracefully rather than break the character.

### 6. Audio, dialogue, and performance integration

- Improve lip sync alignment against real audio. The current loudness/brightness envelope is useful as a fallback but is not phoneme recognition and cannot reliably infer exact mouth shapes from arbitrary recordings.
- Support authored phoneme/viseme tracks and external alignment data, with clear import formats and timing diagnostics.
- Blend speech with jaw motion, expressions, eye behaviour, listening reactions, and head motion.
- Provide a Studio dialogue-performance preview so artists can inspect the complete face while scrubbing or playing a line.
- Keep the runtime interfaces usable from visual scripting, Luau, and native code.

### 7. Studio and asset-pipeline tools

- Character import diagnostics for skeletons, face rigs, morph targets, eye pivots, jaw, materials, groom assets, and LODs.
- A facial animation editor/preview with expression libraries, pose mixing, blink/gaze controls, phoneme/viseme timeline, and live playback.
- Hair groom preview and controls for simulation quality, collision, clumping, and LOD.
- Character performance profiler showing CPU/GPU cost, active strands/guides, simulated joints, morph targets, draw calls, memory, and LOD decisions.
- Clear warnings and fallback behaviour for incomplete or incompatible character assets.

## Performance and scalability requirements

The system must support Gamut's 2D-to-photoreal direction and low-end hardware goals. Use quality tiers and significance budgets for hair, face, and eyes. High-end hardware may use dense strands and richer skin/eye shading; lower tiers should use cheaper hair representations, fewer simulated guides, reduced facial update rates at distance, and simpler shading. Keep close-up characters high quality and avoid abrupt LOD popping.

Animation, hair simulation, eye behaviour, and facial evaluation should be scheduled according to visibility, distance, screen size, importance, and interaction state. Provide deterministic or controllable update modes where replay, networking, or testing requires them.

## Priority implementation sequence

Hair is the next major vertical-slice priority. Do not spend the next cycle scattering effort across many small cosmetic additions. First audit the current renderer, asset pipeline, animation system, Studio architecture, and hardware constraints; then build and validate one complete grooming path end to end.

1. **Focused technical audit and benchmark:** inspect existing hair/groom code (if any), mesh and strand rendering paths, GPU capabilities, asset import/cooking, animation scheduling, collision systems, Studio extension points, and current performance budgets. Record what already exists before designing replacements. Research published strand-hair techniques and compare practical approaches; do not copy proprietary implementations.
2. **MIMIC Groom foundation:** define a documented groom asset format and import/cooking contract; support guides, root attachment, scalp/region masks, clumping, interpolation, density, length, width, colour variation, and validation. Keep the representation extensible to scalp hair, eyebrows, eyelashes, moustaches, beards, sideburns, and body-hair regions.
3. **Visible hair rendering vertical slice:** produce a close-up character with convincing strand-based scalp hair under varied lighting, stable anti-aliasing, correct depth/shadow integration, plausible hair shading, and no distracting transparency artifacts. Measure it rather than relying on screenshots alone.
4. **Motion and simulation:** add controllable guide/bundle simulation with inertia, gravity, wind, damping, collision, attachment constraints, and stable interaction with head/body animation. Avoid independently simulating every render strand when guide-based approaches are more efficient.
5. **Scalable quality tiers:** implement adaptive strand density/segmentation, groom LODs, culling, update scheduling, and reliable card/clump fallbacks. Benchmark low-, mid-, and high-end hardware; avoid abrupt transitions and ensure a useful fallback on low-end systems.
6. **All-region reuse:** prove the same system works for eyebrows, eyelashes, moustaches, beards, sideburns, and body hair using region-specific guides, masks, density, length, and material presets. Do not build these as unrelated special effects.
7. **Studio grooming workflow:** add import diagnostics, groom preview, guide/clump editing or a clearly scoped initial authoring workflow, simulation controls, LOD preview, validation warnings, and profiling. An artist must be able to create and iterate without editing engine internals.
8. **Integrated character proof:** integrate groom assets with the existing Eyes, Expression, animation, skinning, materials, and character pipeline. Then continue the facial deformation, eyelid/eye-material, skin shading, dialogue-performance, and broader Studio workstreams based on measured gaps.
9. **Production validation:** add automated import/simulation/LOD tests, deterministic regression scenes, visual comparisons, stress tests, and documented hardware budgets and limitations.

Inspect the existing implementation before changing architecture, preserve working systems, and make incremental, testable changes. Do not claim production-quality strand hair until rendering, simulation, asset workflow, Studio authoring, region reuse, and performance have all been demonstrated together.

## Completion criteria

This initiative is not complete because a demo character has moving hair or a few facial blend shapes. It is complete when:

- A supported character asset can be imported, validated, previewed, and configured without hand-editing engine internals.
- Hair, eyes, face, skin, and animation work together in motion and under changing lighting.
- Blinking, gaze, expressions, speech, and reactions blend naturally and can be authored in Studio or driven by gameplay.
- Performance tiers work on representative low-, mid-, and high-end hardware with measured budgets and graceful fallbacks.
- Automated tests cover import, animation blending, morph evaluation, eye behaviour, hair simulation, LOD transitions, and regressions; visual test scenes cover quality.
- Known limitations, supported asset formats, and performance measurements are documented.

## Research references

- Capcom, [RE ENGINE 2025](https://www.capcom.co.jp/ir/english/data/oar/2025/re-engine.html): strand hair, character rendering, and multi-platform engine direction.
- Capcom R&D, [RE:2023 Resident Evil 4 Hair Discussion](https://www.youtube.com/watch?v=_1oCmvgNAgs): strand rendering, anti-aliasing, and multi-scattering.
- Capcom R&D, [RE:2023 Strands Physics / Tools](https://www.youtube.com/watch?v=YwvXj8A6CsQ): strand simulation, animation pipeline, and artist tools.
- NVIDIA, [How Capcom Brought Path Tracing to RE ENGINE](https://developer.nvidia.com/blog/qa-how-capcom-brought-path-tracing-to-re-engine-across-pragmata-and-resident-evil-requiem): production constraints and integration of strand hair with lighting.
