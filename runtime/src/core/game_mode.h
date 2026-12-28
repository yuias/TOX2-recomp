#pragma once

// Which game the player chose at start: the story game with a small trainer (Vanilla) or the PvP mod (Versus).
// Set once, either before guest code runs (--mode) or from the start screen while the game shows its first logos,
// and read everywhere else, so plain atomics are enough.

#include <atomic>
#include <optional>
#include <string_view>

namespace tox2 {

enum class GameMode { Versus, Vanilla };

namespace detail {
inline std::atomic<GameMode> g_game_mode{GameMode::Versus};
inline std::atomic<bool> g_game_mode_open{false};
}  // namespace detail

inline GameMode gameMode() { return detail::g_game_mode.load(std::memory_order_relaxed); }
inline void setGameMode(GameMode mode) {
    detail::g_game_mode.store(mode, std::memory_order_relaxed);
    detail::g_game_mode_open.store(false, std::memory_order_release);
}
// Leaves the choice to the start screen. Until it is made, versusMode() is false, so none of the PvP mod runs.
inline void leaveGameModeOpen() { detail::g_game_mode_open.store(true, std::memory_order_release); }
inline bool gameModeOpen() { return detail::g_game_mode_open.load(std::memory_order_acquire); }
// Versus is the default, so tests and tools that never choose keep the PvP behaviour they were written for.
inline bool versusMode() { return !gameModeOpen() && gameMode() == GameMode::Versus; }

// "vanilla" and "versus" as the --mode option and config.json spell them.
inline std::optional<GameMode> parseGameMode(std::string_view text) {
    if (text == "vanilla") return GameMode::Vanilla;
    if (text == "versus") return GameMode::Versus;
    return std::nullopt;
}

}  // namespace tox2
