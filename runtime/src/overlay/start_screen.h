#pragma once

#include <optional>

#include "core/game_mode.h"

namespace tox2 {

// The start screen that asks for Vanilla or Versus, drawn over the game's first logos (design by Raven).
// `highlighted` is the card the keyboard points at (0 Vanilla, 1 Versus); the mouse moves it too. `confirm` picks
// the highlighted card. Returns the mode once one is picked. Between ImGui::NewFrame and ImGui::Render.
std::optional<GameMode> drawStartScreen(int& highlighted, bool confirm);

}  // namespace tox2
