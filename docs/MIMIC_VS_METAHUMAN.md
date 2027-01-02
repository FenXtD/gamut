# MIMIC and MetaHuman, side by side

This page compares what MIMIC Human (Gamut's digital-human system, [MIMIC.md](MIMIC.md)) can do
with what Epic's MetaHuman offers in Unreal Engine 5.6 to 5.9, and lists the work that would take
MIMIC to the same level or past it. It is kept up to date as MIMIC passes land; each pass names its
ADR in [TECHNOLOGY_DECISIONS.md](TECHNOLOGY_DECISIONS.md).

The MetaHuman column is taken from Epic's public documentation, not from running MetaHuman:
Gamut does not ship, copy or measure against MetaHuman assets, and no Epic data is used to build
MIMIC. Sources:

- MetaHuman 5.6 release notes: <https://dev.epicgames.com/documentation/metahuman/metahuman-5-6-release-notes?application_version=5.6>
- MetaHuman 5.7 release notes: <https://dev.epicgames.com/documentation/metahuman/metahuman-5-7-release-notes?application_version=5.7>
- MetaHuman 5.8 release notes: <https://dev.epicgames.com/documentation/metahuman/metahuman-5-8-release-notes-in-unreal-engine?application_version=5.8>
- MetaHuman 5.9 release notes: <https://dev.epicgames.com/documentation/metahuman/metahuman-5-9-release-notes-in-unreal-engine>
- Navigating MetaHuman Creator: <https://dev.epicgames.com/documentation/metahuman/navigating-metahuman-creator?application_version=5.7>
- Audio-driven animation: <https://dev.epicgames.com/documentation/metahuman/audio-driven-animation>
- Real-time animation: <https://dev.epicgames.com/documentation/metahuman/realtime-animation-for-metahumans-in-unreal-engine?lang=en-US>

## Before and after: the lip pass (ADR-1900)

The first pass of this round fixed the most visible flaw in MIMIC's portraits: the lip colour
stopped at the crest of the upper lip, so the upper half of the lip and the Cupid's bow looked like
skin. The colour now follows each face's own lip shape. Left is before, right is after; all three
were rendered with `tools/anatomy/review/mimic_look` under the portrait light.

Mouth close-up, mean face:

![Lip colour before and after, close-up](images/mimic/vermilion_mouth_before_after.jpg)

Front view, mean face:

![Lip colour before and after, front view](images/mimic/vermilion_front_before_after.jpg)

The Nova recipe (tools/anatomy/fit/nova.gbody), a face built with Head Sculpt:

![Lip colour before and after on Nova](images/mimic/vermilion_nova_before_after.jpg)

## Before and after: a soft lip border (ADR-1902)

With the colour over the whole lip, bare lips looked outlined in lipstick. The natural colour now pales
toward the border, which is set off by the white roll, the pale ridge of skin just outside it:

![Lip border before and after](images/mimic/lip_border_before_after.jpg)

## Before and after: the eye occlusion (ADR-1901)

The shade where the lids meet the eye used to fall in three visible steps, and its outer step left a
faint grey band over the top of the iris. Baked characters now fade it smoothly to nothing. Both
renders show the exported bands (`mimic_look occ_mesh=1`), before on the left:

![Eye occlusion before and after](images/mimic/eye_occlusion_before_after.jpg)

## Before and after: stubble and natural lip colour (ADR-1920, ADR-1921)

Next to a MetaHuman portrait the leading man had two tells: half stubble left his jaw bare,
because the follicle dots vanished once a texel was wider than their spacing, and his bare lips
were a salmon slab twice as saturated as measured lips. Stubble now keeps its weight as a
grey-blue shadow, denser on the chin and moustache, and the vermilion follows measured lip
colour (rose, about 10 L* darker than the cheek). `preset=leading_male stubble=0.5 age=0.5`,
before on the left:

![Stubble and lip colour before and after](images/mimic/stubble_lips_before_after.jpg)

## Before and after: cinematic review light and firmer stubble (ADR-1925)

The MetaHuman showcase portrait is lit low-key: one hard warm key, almost no fill, a cool rim, a
black stage. Our review renders only had soft portrait light, which hides bone structure and hides
how flat the skin is. `mimic_look light=cinematic` adds that rig (with shadows and a near-black
background), and under it the stubble was still too faint, so the follicle shadow is now darker and
cooler and covers the cheek a little lower toward the jaw. Mature athletic male, `stubble=0.8
age=0.8`, before on the left:

![Cinematic light and stubble before and after](images/mimic/cinematic_stubble_before_after.jpg)

## Beyond human: fantasy skin (ADR-1927)

MetaHuman Creator only makes people. MIMIC's skin bake can now re-pigment any character toward a
chosen colour (`look.fantasy 1`, `look.fantasy_color R G B`) while keeping every pore, crease, lip
and stubble detail, so orcs, goblins, blue-skinned aliens or pale elves come from the same sliders.
Human, orc (`fantasy_color 0.16 0.26 0.11`, heavy brow and jaw) and a cool-skinned elf
(`0.30 0.36 0.52`, high cheekbones, V jaw, tilted eyes):

![Human, orc and elf skin](images/mimic/fantasy_skin.jpg)

## Feature by feature

"At par" means MIMIC covers what MetaHuman documents. "Ahead" means MIMIC does something
MetaHuman's documentation does not describe. "Behind" lists the gap.

| Area | MetaHuman (UE 5.6/5.7) | MIMIC today | Standing |
|---|---|---|---|
| Where it runs | Creator inside the Unreal Editor on Windows, Linux and macOS since 5.7 | Inside Gamut Studio (Character Creator), the `gamut body` CLI and a C++ API; Linux tested, no cloud service | At par; MIMIC also runs headless from the CLI |
| Licence of the result | Epic's MetaHuman licence; assets tied to Unreal use rules | Built from Meta MHR (Apache-2.0) and Google GNM (Apache-2.0) data plus Gamut code; export to GLB for any engine | Ahead on freedom of use |
| Head shape | Presets, blend between presets, conform to a scan or mesh, transform and sculpt handles (including teeth and eyelashes) | 45 MHR identity components, 253 GNM identity components (170 head; ADR-2630) with GNM's semantic sampler in the API, 34 Head Sculpt handles with a surface falloff (ADR-1641), heritage blends, conform to any head mesh (`mimic::conform`, `gamut body --conform` with OBJ, GLB, FBX or .blend, and the Creator's Conform to mesh card, ADR-2401, ADR-2402, ADR-2404, ADR-2406) with a per-vertex residual for stylised and non-human shapes (ADR-2403) | Close on conform (no texture transfer; the residual rounds sharp tips); behind on teeth and lash sculpt |
| Body shape | Parametric body (5.6), pose-agnostic conform (5.7), full-body Mesh to MetaHuman (5.8), hand and foot circumference | MHR body components, proportions, local girths, pinned measurements solved with `mimic::solve`, breast and buttock soft tissue (ADR-1751) | At par on sliders and measurements; full-body conform to any mesh (ADR-2401) in A or T pose, not pose-agnostic, and without texture transfer |
| Skin | Scan-based texture library, skin tone, texture variation, freckles, custom textures | Procedural skin (`mimic::bake_materials`): ancestry tone, pores, creases, veins, moles, age, wrinkle maps, lip colour that follows the lip shape (ADR-1900) | Behind on photographic detail, ahead on resolution independence and no texture library to ship |
| Makeup | Foundation, eyeshadow, eyeliner, blush, lipstick | Makeup layers in the skin bake, lipstick following the painted lip border | Close; fewer presets |
| Eyes | Iris colour and detail, sclera, eye occlusion and tear line | Procedural iris and sclera, caruncle and tear line geometry, eye occlusion that fades continuously once baked (ADR-1901) | Behind: no plica, simple tear line |
| Teeth and mouth | Teeth shape and variation, sculptable | Procedural teeth, gums, tongue and cavity; no wear, gaps or per-tooth variation | Behind |
| Hair | Strand grooms, custom grooms (5.6), Maya groom exporter, joint-based groom workflow (5.7), eyebrows, lashes, beard, peach fuzz | Hair cards in four styles, review-only fibre hair, engine strand groom with simulation (`engine/groom`), dye controls (ADR-1800), lash clumps, strand body hair and peach fuzz (ADR-1910) | Behind: no shipping strand hair on characters, no curly or braided styles |
| Clothing | Custom clothing (5.6), Fab marketplace content | Fitted garments with a drape solve (ADR-1700), accessories | Behind on content, close on fitting |
| Face rig | Rig Logic with hundreds of controls, the same rig on every MetaHuman | 72 FACS shapes, 52 ARKit shapes, GNM expressions as an option (ADR-1362), pose correctives | Behind on rig depth and control-board editing |
| Animation from video or a phone | Live Link Face, webcam, performance capture | Live Link Face packets (version 6) and face capture files | Close; no webcam solver |
| Animation from audio | Audio-driven facial animation with head movement, blinks and moods | Lip sync from English text and loudness (ADR-0349) | Behind |
| Scripting | Python and Blueprint API (5.7) | C++ API, `.gbody` recipes, CLI | Behind on editor scripting |
| Export | Assemble for cinematic or optimised quality, UE assets | Skinned GLB with ARKit morphs, four LODs, optional textures | At par for engines other than Unreal |

## Roadmap to parity and past it

The order follows what a viewer notices first in a portrait.

1. Face finish, the near-term passes:
   - nostrils that read as shaped openings rather than dark holes from the front;
   - continuous eye occlusion instead of three bands (done for baked bodies, ADR-1901);
   - nostril flare and lip roll at expression time;
   - lashes with thickness and taper instead of flat ribbons, and an upper-lid crease that follows the blink;
   - a tiling micro-detail normal map for pores at close range.
2. Conform: fit MIMIC's head and body to a scan or any mesh. The fit itself landed in ADR-2401
   (`mimic::conform`, whole body or head), and `gamut body --conform` reads OBJ (ADR-2402). The
   per-vertex residual for stylised shapes landed in ADR-2403, GLB, FBX and .blend input in
   ADR-2404, posed meshes in ADR-2405 and the Creator's Conform to mesh card in ADR-2406. Still
   open: transferring the scan's texture, as MetaHuman 5.8's full-body Mesh to MetaHuman does.
3. Shipping strand hair: move the review fibres and the engine strand groom onto exported
   characters, add curly, coily and braided styles and peach fuzz.
4. Rig depth: a control board in Studio with face controls grouped by region, plus correctives
   for blends of several expressions.
5. Audio to face: drive visemes, blinks and head movement from a voice clip without a text
   script.
6. Scripting: expose the Creator to Luau scripts so characters can be built and batch-varied from
   scripts, matching MetaHuman's Python and Blueprint API.

Where MIMIC can go beyond MetaHuman: it is open data and code, it runs without an account or
cloud step, its procedural materials scale to any resolution, it exports to any engine through
GLB, and its whole pipeline runs from the command line, so characters can be generated in bulk and
checked in tests.

### Flyaways on short hair (ADR-1922)

Short grooms no longer grow strays longer than the hair itself; on a 40 mm crop they now curl out at most 10 mm from the mass.

![Flyaways before and after ADR-1922](images/mimic/flyaway_cap_before_after.jpg)

### The nose (ADR-1923)

The ala now reads as its own lobe with a groove where it meets the cheek. The pores on the nose are clean dimples instead of a red rash, and the nostril rim is no longer outlined in dark red-brown.

![Nose before and after ADR-1923](images/mimic/nose_before_after.jpg)
