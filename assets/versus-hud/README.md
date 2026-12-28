# Xillia 2 Versus — Match HUD Art Package

## Overview & Design Direction
- **Theme:** Angular clockwork and dark spirit-art filigree inspired by *Tales of Xillia 2* (dark purple gradient panels `#22123E` → `#120922`, warm gold trim `#D8B254` / `#F6D682`, white damage trail `#F2F2F6`, purple spirit glow `#7E20DF`, and low-HP pink `#FF0C69`).
- **Mirroring:** All directional pieces are authored for **P1 (Left side)** and horizontally mirror cleanly (`scaleX = -1`) for **P2 (Right side)**. No baked text or directional light sources are present.
- **Fonts:** Designed for **Cinzel** (SIL OFL — round numeral, HP/TP/AC numbers, character names) and **Inter** (SIL OFL — control mode labels and sub-labels).

---

## Asset Manifest, Dimensions, 9-Slice Margins & Fill Anchors

| File | Canvas Size (px) | Panel Offset inside Canvas | 9-Slice Margins (`L, T, R, B` px) | Full Edge (Fill Anchor) | Notes |
|---|---|---|---|---|---|
| `hp_bar_frame.png` | `620 × 44` | `(0, 0)` (flush) | `24, 10, 44, 10` | — | Tapered outer-to-center frame with gold bevels |
| `hp_fill_normal.png` | `620 × 44` | `(0, 0)` (flush) | Non-stretching (clip/mask) | **Left edge (`x = 0`) is 100% full** | Clip from right (`x = 620`) toward left (`x = 0`) as HP drops; slanted 38px segments |
| `hp_fill_low.png` | `620 × 44` | `(0, 0)` (flush) | Non-stretching (clip/mask) | **Left edge (`x = 0`) is 100% full** | Pink highlight state (`#FF0C69`); clip from right toward left |
| `hp_damage_trail.png` | `620 × 44` | `(0, 0)` (flush) | Non-stretching (clip/mask) | **Left edge (`x = 0`) is 100% full** | Unsegmented white trail layer rendered behind `hp_fill_*` |
| `tp_bar_frame.png` | `620 × 30` | `(0, 0)` (flush) | `20, 8, 36, 8` | — | Tapered sub-bar frame (active width `560px` inside `620px` canvas for alignment) |
| `tp_bar_fill.png` | `620 × 30` | `(0, 0)` (flush) | Non-stretching (clip/mask) | **Left edge (`x = 0`) is 100% full** | Clip from right (`x = 550`) toward left (`x = 0`) as TP is spent |
| `ac_gear_ring_normal.png` | `220 × 220` | Gear outer radius `94px` centered at `(110, 110)` (`16px` glow padding on all sides) | Fixed-size emblem (no 9-slice) | — | Active state with `#7E20DF` outer spirit glow; draw AC numeral centered at `(110, 110)` |
| `ac_gear_ring_empty.png` | `220 × 220` | Gear outer radius `94px` centered at `(110, 110)` | Fixed-size emblem (no 9-slice) | — | Desaturated/dimmed state when AC = 0 (no glow) |
| `portrait_frame.png` | `150 × 150` | Outer bezel `142 × 142` at `(4, 4)` (`4px` glow padding) | `26, 26, 26, 26` | — | Transparent interior cutout (`11, 11` to `139, 139`) for character portrait |
| `round_dot_won.png` | `56 × 56` | Diamond bezel `44 × 44` at `(6, 6)` (`6px` glow padding) | Fixed-size emblem | — | Illuminated gold/white diamond with outer glow |
| `round_dot_not_won.png` | `56 × 56` | Diamond bezel `44 × 44` at `(6, 6)` | Fixed-size emblem | — | Dark dormant diamond |
| `round_dial.png` | `360 × 120` | Crest housing `320 × 100` at `(20, 10)` (`20px` L/R, `10px` T/B glow padding) | `150, 24, 150, 24` | — | Symmetrical center dial; draw `"ROUND"` + numeral centered at `(180, 60)` |
| `control_mode_chip.png` | `300 × 52` | Outer bezel `292 × 44` at `(4, 4)` | `24, 12, 24, 12` | — | Hexagonal-chamfered chip; draw `MANUAL` / `SEMI-AUTO` / `AUTO` centered at `(150, 26)` |
| `hud-preview-1080p.png` | `1920 × 1080` | Composite reference | — | — | Reference layout showing P1 (normal HP/AC) and mirrored P2 (low HP / empty AC) |

---

## Implementation Notes for P1 / P2 Clipping
- **P1 (Left):** Anchor fills at `x = 0` (outer left edge). To display `f` fraction of HP/TP (`0.0 <= f <= 1.0`), render the UV/source rect `[0, 0, width * f, height]`.
- **P2 (Right):** Flip the sprite horizontally (`scaleX = -1` or mirrored UVs). The visual left edge becomes the **outer right edge** of the screen, so clipping from the center inward works identically without separate P2 textures.
