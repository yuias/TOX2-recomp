# Versus menu art — Drop 3 spec (2026-12-20)

Static fonts, the round-number decision, Match HUD restyle (#4) and Versus menu (#1).

## Static fonts (ship these)

In `fonts/`, official static builds, each family's OFL text already delivered in Drop 2:

| File | Source | Glyphs | Required charset |
|---|---|---|---|
| Cinzel-Regular.ttf | Google Fonts official distribution (v26) | 220 | complete |
| Cinzel-Bold.ttf | Google Fonts official distribution (v26) | 220 | complete |
| Inter-Regular.ttf | rsms/inter official release v4.0, extras/ttf | 2,857 | complete |
| Inter-SemiBold.ttf | rsms/inter official release v4.0, extras/ttf | 2,857 | complete |

Charset verified with fontTools (A–Z, a–z, 0–9, `' - . , : / ( ) + % ×`).
`Cinzel-Full.ttf` / `Inter-Full.ttf` (variable) stay in the folder for reference — do not ship.

## Decision: round numbers are ROMAN

Banners rebuilt as ROUND I, II, III, IV, V (+ FINAL ROUND), matching the HUD dial.
The Arabic banner files from Drop 2 are replaced by these — same filenames
(`banner_round_1..5.png`), new content.

## Match HUD pieces (#4)

All bars 620 wide at design scale; fills are separate layers the overlay clips by fraction
(HP from the player's own side; P2 mirrored by the overlay).

| File | Size | Notes |
|---|---|---|
| hud_portrait_frame.png | 150×150 | Gold frame, corner diamonds; portrait art separate pass |
| hud_hp_frame.png | 620×44 | HP bar frame |
| hud_hp_fill.png | 620×44 | Green gradient fill layer |
| hud_hp_fill_low.png | 620×44 | Red gradient fill layer (low-HP state) |
| hud_tp_frame.png | 620×30 | TP bar frame |
| hud_tp_fill.png | 620×30 | Blue gradient fill layer |
| hud_ac_gear.png | 244×244 (gear 220 at offset 12) | AC gear ring; number is overlay text (Cinzel Bold) |
| hud_ac_gear_empty.png | 220×220 | Muted ring for AC-empty state |
| hud_dot_won.png | 56×56 | Round won — pink fill |
| hud_dot_open.png | 56×56 | Round not won — hollow |
| hud_round_dial.png | 360×120 | "ROUND" baked (Cinzel); numeral is overlay text, Roman |
| hud_control_chip.png | 300×52 | Label (MANUAL / SEMI-AUTO / AUTO) is overlay text (Inter SemiBold) |

HP/TP numbers and player names are overlay text. Chromatus gauge (Ludger only) reuses the
TP frame/fill pattern until its own pass.

## Versus menu (#1)

| File | Size | Notes |
|---|---|---|
| menu_title.png | 548×138 (plate 520×110 at offset 14) | "VERSUS" baked, Cinzel Bold, gold |
| menu_panel.png | 720×460 | Menu body; rows are Drop 1 row_normal / row_highlight |

## Remaining from the original list

Rematch prompt (#7) and Training F2 window (#8) — low priority, not built yet.
Title label mask (#9) — optional, not built. Card/HUD portraits — separate original-art pass.
