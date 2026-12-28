# Gamut Vegetation and environment system

Trees are the gateway drug to open-world scope creep. This page separates what the vegetation system
does today from what it is planned to do.

**Status: existing runtime scatter plus committed starter assets; the full species renderer and authoring workflow remain planned.** See the production specification for the complete asset, authoring, rendering, biome, wind, quality and validation requirements.

## Current implementation boundary

The engine already has terrain splat layers, deterministic terrain-aware foliage scatter, chunk-local retained instance groups, LOD selection and culling. The starter library now adds three original CC0 OBJ blockout meshes (grass, fern, sapling), three SVG 2D card sources and a separate machine-readable catalogue under `library/vegetation/`.

The three OBJ starter models are published in the first-party Gamut Asset Store catalogue and can be installed into a project through the existing OBJ model-import path. They remain intentionally simple blockout geometry, not final high-definition models. The SVG cards remain source artwork pending raster/texture import support.

What exists today, with its decision record:

| Feature | Status |
|---|---|
| Deterministic scatter per terrain chunk, rebuilt only where the terrain changed | Done |
| Natural placement: blue-noise minimum spacing, noise clumping into patches, soft slope and height edges | Done; patches are one shared noise per layer, no per-instance colour variation yet |
| Spacing between species (priority and footprint, trees clear grass from their trunks) | Done; origins only, no shade falloff |
| Procedural grass tufts as the default species | Done; vertex-coloured blades, no alpha cards; sways and bends with the starter leaves material |
| Cluster dissolve before the draw distance (screen-door dither, smoothed by TAA) | Done |
| Shared painted density, Plant and Clear brushes | Done |
| Per-species density channels and the Terrain Tools species palette | Done |
| Scene wind read by every vertex function; starter foliage shader bends and flutters with it | Done |
| Procedural broadleaf and conifer trees with wind | Done, blob crowns without leaf cards |
| Branched procedural trees with individual leaves | Done; growth presets Oak, Birch, Pine, Willow, Bush and branch density, gnarliness, droop, twist, leaf size and leaf density controls; flat-colour geometry leaves, no textured leaf cards |
| Procedural trees as a foliage species (Add Tree Foliage) | Done; one merged mesh and material per species |
| Octahedral impostors for far trees | Done; baked on Background jobs in the Player and Studio, no parallax |
| Local wind zones, gusts, character interaction (grass bending) | Done: WindZone (directional or spherical, Unity-style main/turbulence/pulse), gust bands rolling along the wind, FoliageBender pushes grass aside; 4 zones and 16 benders near the camera |
| Biome presets, seasonal variants | Missing |
| Collision for scattered trees | Missing |

## Architecture direction

Keep terrain splat painting and existing deterministic scatter compatible. Introduce reusable species definitions with stable IDs and near/mid/far representations. Place instances in bounded terrain-chunk/species clusters, use projected-size LOD with hysteresis, per-instance fade, density and shadow budgets, alpha-clipped cards with coverage-preserving mipmaps, and GPU-side wind with conservative bounds.

The authoring workflow should include species palette, paint/erase/replace/density/smooth tools, terrain and biome filters, blue-noise placement, manual protected instances, non-destructive regeneration and stroke undo/redo. Biomes should combine species, terrain layers, slope, altitude, moisture and seasonal variants. Include forest-floor assets, roots, vines, logs, rocks, reeds, litter and dead vegetation, not only green plants.

## Engine comparison takeaways

- Unreal-style reusable foliage types and per-species placement/scalability policies.
- Unity-style authored 3D-to-billboard transitions, with explicit billboard lighting and shadow limitations.
- Godot-style spatially partitioned instance batches with tight bounds, rather than one enormous forest batch.

These are design references, not copied implementations. The production specification defines the acceptance gates and full coverage checklist.
