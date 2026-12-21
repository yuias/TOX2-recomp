# Versus menu art — Drop 1 spec (2026-12-20)

High-priority screens from `handover-2026-12-20-update.md`: Fighter Select (#2) and Arte Selector (#3).
All pieces are original vector-drawn art (Python/PIL, `build_drop1.py`). No game art, logos,
screenshots or game fonts. Transparent PNG, sized for the 1920×1080 overlay design scale.

## Fonts (both SIL Open Font License 1.1 — free to ship)

- Titles: **Cinzel** (Bold/Regular)
- Body: **Inter** (Regular/SemiBold)
Font files are in `fonts/` next to this spec; keep their OFL licence text with the release.

## Palette

- Panel: dark purple gradient (34,18,62) → (18,9,34)
- Border / title gold: (216,178,84); bright gold (246,214,130); dim gold (150,122,62)
- Body text white (242,242,246); secondary (168,160,190)
- Glow purple (126,32,223); highlight pink (255,12,105) — pink = highlighted/selected state

## Assets and 9-slice margins

Glow states (selected/highlight) are baked with a transparent glow margin — draw them at the
listed canvas size, the visible panel sits inside the margin.

| File | Canvas | Panel inside | 9-slice (L,T,R,B) | Notes |
|---|---|---|---|---|
| card_normal.png | 480×660 | full canvas | 28,28,28,28 | Fighter card, gold |
| card_selected.png | 524×704 | offset 22,22 | 50,50,50,50 | Pink border + glow |
| card_ready.png | 480×660 | full canvas | 28,28,28,28 | Bright gold, sheen band top |
| row_normal.png | 840×76 | full canvas | 20,20,20,20 | Version/control rows |
| row_highlight.png | 872×108 | offset 16,16 | 36,36,36,36 | Pink + glow, cursor triangle |
| badge_ready.png | 272×104 | offset 16,16 | fixed size | READY pill, gold |
| slot_empty.png | 128×128 | full canvas | fixed size | Muted border, inner hint |
| slot_filled.png | 128×128 | full canvas | fixed size | Gold |
| slot_selected.png | 164×164 | offset 18,18 | fixed size | Pink + glow |
| arte_row_normal.png | 800×68 | full canvas | 18,18,18,18 | Arte name left, TP cost right (overlay text) |
| arte_row_highlight.png | 832×100 | offset 16,16 | 34,34,34,34 | Pink + glow, cursor triangle |
| tab_normal.png | 280×68 | full canvas | 16,16,16,16 | Weapon tab, inactive |
| tab_active.png | 280×68 | full canvas | 16,16,16,16 | Weapon tab, pink underline |

P2 uses the same pieces mirrored by the overlay (pairs are symmetric by design).

## Not in this drop

Versus menu (#1), Match HUD restyle (#4), round banners (#5), forfeit bar (#6),
rematch prompt (#7), Training F2 window (#8), VERSUS title mask (#9). Portrait art for the
cards is not included — cards ship as frames; portraits need their own original-art pass.
