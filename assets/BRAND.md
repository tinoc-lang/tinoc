# Tinoc Brand & Media Kit

Official logos, icons, README banners, social preview card, and color guidelines for **Tinoc** (`beta-v1.0-p1`).

All SVGs use pure vector paths (outlined typography, zero external font dependencies) so they render identically on GitHub, browsers, macOS, Linux, Windows, and mobile.

## Color Palette

### Dark Mode (Primary)

| Role | Name | Hex | Contrast on `#0B0E0D` |
|---|---|---|---|
| Background | Obsidian | `#0B0E0D` | — |
| Surface Border | Slate Moss | `#1F2A25` | — |
| Primary Mark / Wordmark | Signal Emerald | `#10D48B` | 9.98:1 (AAA) |
| Accent Slice / Badge Text | Jade Highlight | `#4AF2B3` | 13.52:1 (AAA) |
| Primary Ink | Ink Light | `#EEF3F0` | 17.28:1 (AAA) |
| Muted Ink | Stone Sage | `#8E9B95` | 6.72:1 (AA+) |

### Light Mode

| Role | Name | Hex | Contrast on `#F6F8F7` |
|---|---|---|---|
| Background | Paper | `#F6F8F7` | — |
| Surface Border | Mist | `#D8E2DD` | — |
| Primary Mark / Wordmark | Pine Jade | `#0D6E4D` | 5.87:1 (AA) |
| Accent Slice | Pine Highlight | `#0F8A5E` | 4.25:1 (4.54:1 on `#FFFFFF`) |
| Primary Ink | Ink Dark | `#0D110F` | 17.83:1 (AAA) |
| Muted Ink | Forest Slate | `#525E58` | 6.16:1 (AA) |

## Files

### Vector (`assets/svg/`) — 11 files
- `tinoc-icon.svg` — Transparent T-monolith emblem (512×512)
- `tinoc-icon-square.svg` — Obsidian squircle app icon / favicon (512×512)
- `tinoc-icon-mono-dark.svg` / `tinoc-icon-mono-light.svg` — Single-color monochrome marks (512×512)
- `tinoc-logo.svg` / `tinoc-logo-dark.svg` — Horizontal lockups (800×240)
- `tinoc-stacked.svg` / `tinoc-stacked-dark.svg` — Stacked vertical lockups (560×560)
- `tinoc-banner-dark.svg` / `tinoc-banner-light.svg` — GitHub README banners (1280×420)
- `tinoc-social-card.svg` — Open Graph / Twitter social preview card (1200×630)

### Raster (`assets/png/`) — 19 files
- Icons: `tinoc-icon.png`, `tinoc-icon-{512,256,128,64,32}.png`, `tinoc-icon-square-512.png`, `tinoc-icon-mono-{dark,light}.png`
- Web / Mobile favicons: `favicon-16.png` (16×16), `favicon-32.png` (32×32), `apple-touch-icon.png` (180×180)
- Lockups (2× retina): `tinoc-logo.png`, `tinoc-logo-dark.png` (1600×480), `tinoc-stacked.png`, `tinoc-stacked-dark.png` (1120×1120)
- Banners (2× retina): `tinoc-banner-dark.png`, `tinoc-banner-light.png` (2560×840)
- Social preview: `tinoc-social-card.png` (1200×630)

## Usage Guidelines
- Keep clear space around the T-monolith equal to at least 25% of the mark height.
- Do not stretch, rotate, add drop shadows, or recolor outside the official palette.
- Use `tinoc-banner-dark.svg` and `tinoc-banner-light.svg` together inside a `<picture>` element for automatic dark/light switching on GitHub.
