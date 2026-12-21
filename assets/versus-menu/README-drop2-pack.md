# Xillia 2 Versus — Drop 2 UI & Menu Art Package

## Included Items
1. **License Files (`licenses/`):**
   - `Cinzel-OFL.txt` — Official SIL Open Font License 1.1 with Natanael Gama copyright & Reserved Font Name notice.
   - `Inter-OFL.txt` — Official SIL Open Font License 1.1 with The Inter Project Authors copyright & Reserved Font Name notice.
   - *Note on full font binaries:* This environment cannot download external `.ttf`/`.otf` binaries from Google Fonts or GitHub. Drop the official unmodified `Cinzel-Regular.ttf` / `Cinzel-Bold.ttf` (from `google/fonts/ofl/cinzel`) and `Inter-Regular.ttf` / `Inter-SemiBold.ttf` (from `rsms/inter/releases`) alongside these two license files so the full glyph set (`A–Z`, `a–z`, `0–9`, `' - . , : / ( ) + % ×`) ships unmodified.
2. **Direction Icons (`menu-pieces/dir_icon_*.png`, 32×32 px):**
   - `dir_icon_neutral.png`, `dir_icon_up.png`, `dir_icon_side.png`, `dir_icon_down.png` — Gold clockwork-diamond directional badges for Arte slots.
3. **Priority Overlay & Menu Pieces (`menu-pieces/`):**
   - **#6 Forfeit Bar (`forfeit_bar_frame.png` + `forfeit_bar_fill.png`, `520×56`):** Crimson-pink (`#FF0C69`) progress fill anchored on the **left edge (`x = 0` is 100% full)**, expanding left-to-right over the 2.0s `Hold L3 + R3` window.
   - **#5 Round Banners (`round_banner_frame.png`, `960×180`):** Wide clockwork-crest ribbon for `ROUND 1/2/3`, `FIGHT`, and `K.O.` text overlays.
   - **#1 Versus Menu (`menu_header_banner.png`, `menu_row_normal.png`, `menu_row_selected.png`, `versus_panel_frame.png`):** Native *Tales of Xillia 2*-style slanted parallelogram menu list (left) paired with a chamfered rules/stage/presets panel (right).
   - **#7 Rematch Prompt (`rematch_modal_frame.png`, `520×320`) & #8 Training F2 Window (`training_f2_window.png`, `680×560`):** Modular 9-slice containers.

---

## Asset Manifest, Dimensions, 9-Slice Margins & Fill Anchors

| File | Canvas Size (px) | Panel Offset inside Canvas | 9-Slice Margins (`L, T, R, B` px) | Full Edge (Fill Anchor) |
|---|---|---|---|---|
| `dir_icon_neutral.png` | `32 × 32` | `(0, 0)` | Fixed icon | — |
| `dir_icon_up.png` | `32 × 32` | `(0, 0)` | Fixed icon | — |
| `dir_icon_side.png` | `32 × 32` | `(0, 0)` | Fixed icon | — |
| `dir_icon_down.png` | `32 × 32` | `(0, 0)` | Fixed icon | — |
| `forfeit_bar_frame.png` | `520 × 56` | `508 × 44` at `(6, 6)` (`6px` glow pad) | `28, 14, 28, 14` | — |
| `forfeit_bar_fill.png` | `520 × 56` | `(0, 0)` | Non-stretching (clip/mask) | **Left edge (`x = 0`) is 100% full** (fills left → right over 2s) |
| `round_banner_frame.png` | `960 × 180` | `888 × 136` at `(36, 22)` (`36px` L/R, `22px` T/B glow pad) | `420, 56, 420, 56` | — |
| `menu_header_banner.png` | `820 × 96` | `804 × 72` at `(8, 12)` | `36, 18, 36, 18` | — |
| `menu_row_normal.png` | `640 × 74` | `(0, 0)` | `36, 14, 42, 14` | — |
| `menu_row_selected.png` | `640 × 74` | `626 × 62` at `(8, 6)` | `36, 14, 42, 14` | — |
| `versus_panel_frame.png` | `740 × 520` | `724 × 504` at `(8, 8)` | `40, 40, 40, 40` | — |
| `rematch_modal_frame.png` | `520 × 320` | `504 × 304` at `(8, 8)` | `32, 32, 32, 32` | — |
| `training_f2_window.png` | `680 × 560` | `668 × 548` at `(6, 6)` | `28, 64, 28, 28` | — |
