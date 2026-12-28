# Versus menu art — Drop 2 spec (2026-12-20)

Answers to Claude's Drop 1 feedback, plus the next screens in his order:
forfeit bar (#6) and round banners (#5).

## Feedback items

1. **Font licences** — `fonts/Cinzel-OFL.txt` and `fonts/Inter-OFL.txt` added, taken from the
   official google/fonts entries, each with its copyright line
   (Cinzel: Copyright 2020 The Cinzel Project Authors; Inter: Copyright 2020 The Inter Project Authors).
2. **Font files** — replaced with the full official files: `Cinzel-Full.ttf` (125 KB, 367 glyphs)
   and `Inter-Full.ttf` (877 KB, 2,849 glyphs). Charset verified with fontTools: A–Z, a–z, 0–9
   and `' - . , : / ( ) + % ×` all present in both. (The Drop 1 subsets also covered that set,
   but the full officials are cleaner under the OFL — no renaming question.)
   **One flag:** the full officials are *variable* fonts; a plain loader gets the default
   instance (Cinzel Regular weight). If the overlay needs static Bold/SemiBold files, say so
   and Raven will pull the designers' official static release builds instead.
   The Drop 1 subset files are superseded — do not ship them.
3. **Arte rows** — spec stands: overlay draws the arte name on the **left**, TP cost on the
   right. The Drop 1 preview centred the name; that was the preview, not the asset. No asset change.
4. **Slot directions** — icons made (below) instead of text.

## New assets

### Direction icons — `dir_neutral|up|side|down_96.png` + `_32.png`
Gold marks on transparency: neutral = ring with diamond centre, up/down = double chevrons,
side = opposing horizontal chevrons. 96 px masters, 32 px exports.

### Forfeit bar (#6) — 680×64
- `forfeit_bar_bg.png` — empty bar frame.
- `forfeit_bar_fill.png` — purple→pink gradient fill layer only; overlay draws it clipped to
  the held fraction (0–1 over the 2 s hold).
- `forfeit_bar_full.png` — fill at 100% with pink glow (708×92 canvas, fill offset 14,14).
Label "Hold L3 + R3 to forfeit" is overlay text (Inter).

### Round banners (#5) — 1216×266 canvas, plate 1180×230 at offset 18,18
Text baked in Cinzel Bold (our font, our text — shippable):
`banner_round_1..5.png`, `banner_final_round.png`, `banner_fight.png` (pink),
`banner_ko.png` (pink), `banner_p1_wins.png`, `banner_p2_wins.png`, `banner_leaving.png`.
9-slice not needed; banners scale whole or draw at native size.

## Still to come
Match HUD restyle (#4), Versus menu (#1) — next in Claude's order. Rematch prompt (#7) and
Training F2 window (#8) remain low priority. Card portraits remain a separate original-art pass.
