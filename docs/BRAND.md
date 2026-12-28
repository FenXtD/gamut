# Brand

The Gamut mark is three ribbons wrapped around a ring. It is one colour, flat, and built from
circles, so it holds up on a favicon, an embroidered shirt or a billboard without a second
version. There is no mascot and nothing else to the identity: the mark, the wordmark and two
colours.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="../assets/brand/gamut-logo-dark.svg">
    <img src="../assets/brand/gamut-logo-light.svg" alt="Gamut logo" width="420">
  </picture>
</p>

All files are in [`assets/brand/`](../assets/brand/) and are licensed with the repository
(Apache-2.0). Earlier logos and mascots were removed from the tree; they remain in git history
(commit `42f3ada3`, folder `archive/brand/`).

## Which version to use

The brand sheet ([`source/gamut-brand-sheet.png`](../assets/brand/source/gamut-brand-sheet.png))
shows the idea in five treatments: a chrome render with a spectrum flare, monochrome chrome, single
colour, outline and an app icon. We use the single-colour version, and only that one.

- Chrome and the flare look good large on black and fall apart everywhere else: on white, in one
  colour print, at 16 px, next to other logos in a "supported engines" row. They also date fast.
  Unreal, Unity and Godot all ship a flat one-colour mark for the same reason.
- The outline version turns to noise below about 64 px.
- Single colour reads at every size, prints in one ink and can be cut from vinyl or stitched.

So: white mark (Paper) on dark backgrounds, black mark (Ink) on light ones. Never both, never a
gradient, never the chrome render as the logo. The sheet stays in the repo as the record of where
the shape came from.

## Construction

Each ribbon is a crescent cut from two circles, plus a thin back edge drawn on a third circle that
touches the crescent's outer curve at its tip. The back edge stops just short of the next ribbon,
which is what makes the ribbons look like they pass behind each other. The other two ribbons are
the first one rotated by 120 degrees around the ring.

The circles were fitted to the single-colour version on the sheet and rounded. The numbers are at
the top of [`tools/brand/build.py`](../tools/brand/build.py); the outline in `gamut-mark.svg` is
21 circular arcs and nothing else.

There are two weights:

- `gamut-mark.svg`: the normal mark, line weight 14 on a mark radius of 450.
- `gamut-mark-small.svg`: heavier lines (26) for 32 px and below. The favicon and the small icon
  sizes use it automatically.

## Files

| File | Use |
|---|---|
| `gamut-mark.svg` | The mark alone. Uses `currentColor`, so it takes the text colour where it is inlined |
| `gamut-mark-small.svg` | The heavier mark for 32 px and below |
| `gamut-wordmark.svg` | GAMUT alone, `currentColor` |
| `gamut-logo-dark.svg`, `gamut-logo-light.svg` | Mark and wordmark side by side, for dark and light backgrounds |
| `gamut-icon.svg` | App icon: the white mark on an Ink tile |
| `favicon.svg`, `favicon.ico` | Browser icon, from the small mark |
| `gamut.ico` | Windows executable icon (the small mark at 48 px and below) |
| `social-preview.png` | 1280 x 640 GitHub social preview |
| `png/` | The mark in white and black at 1024, 512 and 256 px, both logos, the icon at 1024, 512 and 192 px, the Apple touch icon, the Studio splash and the game splash |

Studio shows `editor/data/brand/gamut_mark.png` on its start screen, and the player uses
`engine/player/src/gamut_icon_png.inc` as its default window icon. Both are generated.

To rebuild everything after changing the construction:

```bash
pip install numpy pillow shapely cairosvg
python3 tools/brand/build.py
python3 tools/brand/embed_icon.py
```

A rebuild with no changes leaves git clean.

## Wordmark

Write the name as Gamut in running text and GAMUT in the wordmark. The editor is Gamut Studio.
The wordmark is drawn as paths, not set in a font: square letters with rounded corners, one stroke
width, and an A without a crossbar. Use the files rather than typing GAMUT in another typeface next
to the mark.

## Spacing and size

- Leave clear space of at least a quarter of the mark's height on every side.
- In the horizontal logo the wordmark is a little under a sixth of the mark's height and sits on
  its centre line. Don't rearrange it; use the mark alone where the logo doesn't fit.
- Smallest sizes: 16 px for the mark (use the small version), 96 px wide for the full logo.
- On photos, put the mark on a solid Ink or Paper panel, or use the app icon.

## Colour

| Name | Hex | Use |
|---|---|---|
| Ink | `#0A0B0D` | The mark on light backgrounds, dark backgrounds, the icon tile |
| Paper | `#F2F2F0` | The mark on dark backgrounds, light backgrounds |
| Grey | `#8A8F98` | Small captions on cards and splash screens |

The mark has no colour of its own. Studio's amber accent (`kAccent`, `#F7A33A`, in
`engine/ui/include/gamut/ui/style.hpp`) belongs to the editor's interface, not to the logo; don't
tint the mark with it.

## Motion

Studio opens with a short reveal (`Editor::draw_intro` in `editor/src/launcher.cpp`): the mark
fades in while it grows from 92 % to full size and rises a few pixels, the letter-spaced wordmark
follows 0.3 s later, and after a short hold the card fades into the start screen. The whole thing
lasts 1.6 s and any key or click jumps to the fade. If you animate the mark anywhere else, keep to
the same rules: fades and small, eased moves only. No spinning, no light sweeps, no sound.

## Don't

- Recolour the mark, add gradients, glows, shadows or bevels, or use the chrome render as the logo.
- Stretch, rotate, outline or redraw it.
- Put it inside another shape (the app icon tile is the one exception).
- Add a character, mascot or second symbol next to it.
