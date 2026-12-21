#pragma once

#include <array>
#include <cstdint>

#include "tox2/ppu_context.h"

namespace tox2 {

// Called by the dispatcher for each title-script native call (index into the native table). Returns true when it
// handled the call itself (the native must not run; r3 holds its result), false to run the native as usual.
bool handleScriptNative(Tox2PpuContext* ctx, std::uint8_t* base, std::uint32_t index);

bool battleTestEnabled();
// Research: logs the battle settings the game filled in, at the entry of fn_00318f74 (the switch to battle).
inline constexpr std::uint32_t kBattleSwitch = 0x00318f74;
void logBattleSettings(const Tox2PpuContext* ctx, const std::uint8_t* base);
// The 0x28-byte request of the game's start-battle script command (#1141), as words: +0x00 encounter (it picks the
// arena), +0x08 type, then up to three slots: enemy +0x0c/+0x10/+0x14 with its second value +0x18/+0x1c/+0x20.
using BattleRequest = std::array<std::uint32_t, 10>;
// Local VS: the desert arena (encounter 0x33, found 2026-12-18) with one enemy of its own kind; the match hides it.
// A request without an enemy ends the battle as won at once.
inline constexpr BattleRequest kLocalVsBattle = {0x33, 0, 0, 0x2d5, 0, 0, 1, 0, 0, 0};
// Any thread: queue a battle; the next script native on the game thread starts it.
void requestBattle(const BattleRequest& request);
// Window thread: queue the TOX2_BATTLE_TEST request (F10).
void requestTestBattle();
// Any thread: queue moving an actor to (x, y, z), given as float bits; the next script native on the game thread
// does it through the game's own position setter, so the move sticks.
// With face_like set, the actor also takes that actor's facing (research: see runQueuedMove).
// turn_around: face the opposite way of face_like (player 1 facing the enemy's start, at a rematch).
void requestActorMove(std::uint32_t actor, const std::array<std::uint32_t, 3>& position, std::uint32_t face_like = 0,
                      bool turn_around = false);
// Any thread: queue shrinking an actor out of sight (its model scale), on the game thread like a move.
void requestActorShrink(std::uint32_t actor);
// Game thread, from the script dispatcher: start the queued battle through the game's own script command.
void runQueuedBattle(Tox2PpuContext* ctx, std::uint8_t* base);

}  // namespace tox2
