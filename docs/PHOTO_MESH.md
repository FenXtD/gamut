# Photo to mesh

One photo in, one closed and textured model out, offline, with no machine learning. It will not
replace photogrammetry, but it is very good at turning a prop photo into a placeholder in seconds.

`gamut photo` turns one picture into a textured, closed 3D model. It runs offline, with no machine learning and no network.

```sh
gamut photo hero.png --out hero.glb --width 1.8 --mask-png hero_mask.png --depth-png hero_depth.png
```

The result is a binary glTF with the photo and a normal map embedded. It imports into a Gamut project like any other model and opens in Blender, Godot, Unity or Unreal.

## What you get

- Seen from the photo's camera, the model is the photo, pixel for pixel: the base colour texture is the image itself, projected straight onto the front.
- The depth is estimated. A single photo does not contain it, so two classical cues stand in for it:
  1. Silhouette inflation. The outline of the subject is "blown up" like a balloon: the engine solves a Poisson equation inside the outline, which turns a disc into a hemisphere and a long strip into a half-cylinder. Arms, legs, heads and bodies get round cross-sections whose thickness follows their width.
  2. Shading relief. Fine light and dark detail becomes bumps and creases (lit ridges rise, dark folds sink), both in the geometry and, at full image resolution, in a normal map.
- The back is inflated the same way (thinner, `--back-depth`) and shares the outline with the front, so the model is watertight and can be 3D printed, voxelised or used as a collision mesh.
- The model stands on y = 0, centred, facing +Z, `--width` metres along the photo's longer side, with automatic LODs.

## What you do not get

- A metric replica. Side views are a guess: hair, loose clothing and overlapping limbs inflate together, and a person photographed head-on gets a body shaped like a rounded plaque, not a scanned body.
- Correct depth from shading when the photo has strong shadows or coloured lighting. Use `--invert-detail` for backlit subjects or lower `--detail`.
- An accurate back. The back carries the front's colours mirrored through the model.

For a true replica, take 30-100 overlapping photos around the subject and run photogrammetry (COLMAP or Meshroom), then import the mesh.

On a 600 x 600 render of the (since retired) Mannequin F against sky and cobblestones, the graph cut takes about 3 s on one core and a 256 grid gives 39k triangles; with a plain backdrop the whole command takes about half a second.

## Getting a clean outline

The outline matters more than anything else. In order of preference:

1. A PNG with a transparent background (`--mask alpha`, chosen automatically when at least 0.5% of the pixels are transparent).
2. A plain backdrop (`--mask border`): pixels connected to the image border and close to the border's median colour are background. Raise `--tolerance` for uneven backdrops, lower it when the subject is close to the backdrop colour. Pixels inside the subject that happen to match the backdrop are kept, because the fill only spreads from the border.
3. Any other background (`--mask segment`, chosen automatically when fewer than nine in ten border pixels match the border's median colour): GrabCut. A band along the image edge is taken as background; colour mixture models of background and subject are fitted and a graph cut (Boykov-Kolmogorov max-flow) separates them, five rounds at up to 512 pixels. It needs the subject inside the frame, away from the edges, and different in colour from what touches it. Shadows on the floor next to the subject are usually kept as subject.
4. No subject (`--mask none`, or automatic when the backdrop covers under 1% of the frame or the graph cut finds nothing): the whole frame is the subject and becomes a relief panel.

Check `--mask-png` before adjusting anything else.

## Options

| Option | Default | Meaning |
|---|---|---|
| `--out` | (required) | Output `.glb`. |
| `--resolution` | 256 | Grid vertices along the longer side, 16-2048. 256 gives about 120k triangles for a subject covering half the frame. |
| `--width` | 1 | Size along the photo's longer side, metres. |
| `--inflation` | 0.8 | Roundness: 1 is round, 0 is flat. |
| `--detail` | 0.015 | Shading relief depth, metres. 0 turns it off. |
| `--detail-radius` | 0.02 | Size of the detail kept as relief, as a fraction of the image. Larger values turn broader shading into shape. |
| `--back-depth` | 0.6 | Back thickness relative to the front. |
| `--mask`, `--tolerance` | auto, 0.12 | Subject mask: `auto`, `alpha`, `border`, `segment` or `none`, see above. |
| `--invert-detail` | off | Lit areas sink instead of rising. |
| `--no-back` | off | Front shell only (open at the back). |
| `--no-normal-map` | off | No relief normal map. |
| `--unlit` | off | The material ignores scene lighting and shows the photo's own shading: exact colours from every angle, no relighting. |
| `--mask-png`, `--depth-png` | | Write the mask and a depth preview for inspection. |

## C++

```cpp
#include "gamut/assets/photo_mesh.hpp"

auto photo = gamut::render::load_image("hero.png");
gamut::assets::PhotoMeshSettings settings;
settings.width = 1.8f;
auto result = gamut::assets::photo_to_mesh(*photo, settings);
if (result) (void)gamut::assets::save_textured_glb(result->model, "hero.glb");
```

`photo_to_mesh` returns a `CookedModel`, so it can also go straight into a scene through the same path as imported models. `photo_subject_mask` and `inflate_silhouette` are exposed for tools that want only one stage.

## References

- T. Igarashi, S. Matsuoka, H. Tanaka. "Teddy: A Sketching Interface for 3D Freeform Design." SIGGRAPH 1999.
- M. Dvoroznak, D. Sýkora, C. Curtis, B. Curless, O. Sorkine-Hornung, D. Salesin. "Monster Mash: A Single-View Approach to Casual 3D Modeling and Animation." SIGGRAPH Asia 2020.
- C. Rother, V. Kolmogorov, A. Blake. "GrabCut: Interactive Foreground Extraction using Iterated Graph Cuts." SIGGRAPH 2004.
- Y. Boykov, V. Kolmogorov. "An Experimental Comparison of Min-Cut/Max-Flow Algorithms for Energy Minimization in Vision." IEEE PAMI 2004.
- Khronos glTF 2.0 and `KHR_materials_unlit`.
