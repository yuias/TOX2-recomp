#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "core/game_faces.h"
#include "imgui.h"
#include "overlay/local_vs_model.h"
#include "overlay/overlay_model.h"

namespace tox2 {

// Draws the overlay's single "tox2" window with its four sections (stats, settings, capture, RSX
// unimplemented). Must be called between ImGui::NewFrame and ImGui::Render, on the thread that owns
// `state`. User actions go through the provider callbacks in `sources` (a missing provider disables the
// control) and `state.dump_requested`; the cached values in `state` are refreshed by OverlayState::refresh.
void drawOverlayWindow(OverlayState& state, const OverlaySources& sources);
// The PvP window (F2).
void drawPvpWindow();
// The Vanilla game's F2 window: All Items, All Gear and the party pickers.
void drawTrainerWindow();
// The PvP HUD (F5): FPS, the 1v1 state, both players' HP and the rules switched on, in a window that takes no input.
void drawPvpHud(const OverlayState& state);
// Local VS's in-battle display: the two players' life bars across the top, as a fighting game, with the rounds
// between them. Its match settings are not shown: they are chosen before the battle.
// declined: the players turned the rematch down; the bar says how to leave.
void drawVersusTopBar(bool declined);
// The characters' portraits as one texture laid out as core/game_faces.h's FaceAtlas, with the match HUD pieces
// below them when appendVersusHudArt added them; texture 0 until loaded. `height` is the texture's height.
void setVersusFaces(std::uint64_t texture, std::uint32_t present, std::uint32_t height);
// Adds the match HUD pieces (embedded PNGs) under the portraits in `atlas`, growing it. False when a piece could not
// be decoded; the HUD is then drawn without them. Runs on any thread, before setVersusFaces hands the texture over.
bool appendVersusHudArt(FaceAtlas& atlas);

// Raven's menu pieces (assets/versus-menu, SPEC-drop1/3).
enum class MenuPiece {
    CardNormal,
    CardSelected,
    CardReady,
    RowNormal,
    RowHighlight,
    BadgeReady,
    ArteRowNormal,
    ArteRowHighlight,
    TabNormal,
    TabActive,
    DirNeutral,
    DirUp,
    DirSide,
    DirDown,
    MenuPanel,
    MenuTitle,
    RoundRibbonSlot,  // drawn by the round banner code, not through drawMenuPiece
    TrainingWindow,
};
// Whether the menu pieces are loaded (with the HUD art).
bool menuArtLoaded();
// The font for the round ribbon text (Cinzel); null for the overlay's own.
void setVersusTitleFont(ImFont* font);
// The F2 window's background in Local VS and Training: the Training window frame (pvp::BackgroundHook).
bool drawDuelWindowFrame(ImDrawList* draw, ImVec2 min, ImVec2 max);
// Draws `piece` so its visible panel fills `min`..`max` (a glow margin baked into the piece is drawn outside), the
// edges kept at `scale` of their size (9-slice); fixed-size pieces are stretched whole. False when not loaded.
bool drawMenuPiece(ImDrawList* draw, MenuPiece piece, ImVec2 min, ImVec2 max, float scale);
// Whether character `character`'s (1 Jude .. 9 Ludger) portrait is loaded.
bool versusFaceLoaded(std::uint32_t character);
// Draws that portrait clipped to a circle, mirrored left to right when asked. False when it is not loaded.
bool drawFaceDisc(ImDrawList* draw, ImVec2 centre, float radius, std::uint32_t character, bool mirrored);
// The rematch / reset prompt: each player's Yes/No choice (0 Yes, 1 No) and whether they confirmed it.
// A big centred announcement over the arena ("K.O.", "ROUND 2", "FIGHT!").
void drawRoundBanner(const char* text);
void drawRematchPrompt(const std::array<int, 2>& choice, const std::array<bool, 2>& locked);
// Forgets the full HP drawn for each player, at the start of a new Local VS battle.
void resetVersusTopBar();
// F3: starts the 1v1 match as the PvP window's button does (in battle only), or ends a running one.
void togglePvpMatch();
// Local VS: whether a battle is running, and starting the 1v1 match the way F3 does (no effect outside battle).
bool pvpInBattle();
void startPvpMatch();
// Local VS: ends the 1v1 match when its battle is over, so the next duel starts its own.
void endPvpMatch();
// Local VS: empties party positions 3 and 4 for the coming battle, so only the two players fight, keeping the list
// as it was; restoreLocalVsParty puts it back after the battle. False when the list could not be read or written.
bool trimLocalVsParty();
void restoreLocalVsParty();
// Local VS: puts P1's character in party position 1 and P2's in position 2 (trading places with whoever held
// them), raises both to the picked level and gives All Gear. Returns the reason when it could not, or nothing.
// Keeps the Local VS rules in force after the pick: empties L1 artes added to Balanced Ludger. Cheap when no
// rule is on; call it regularly (the overlay does every few frames).
void enforceLocalVsLocks();
// The weapons for the Local VS weapon row, read from localvs-weapons.txt next to the game; empty (no row) without it.
WeaponCatalog loadLocalVsWeapons();
std::optional<std::string> applyLocalVsPicks(const LocalVsModel& model);
// True once after a 1v1 started, so the overlay can open the HUD with it.
bool takePvpHudWanted();

}  // namespace tox2
