#pragma once

#include <cstdint>

namespace tox2 {

// Versus combo damage scaling, from the combo design draft (tox2-fighting-game-combo-decay-character-rules.md,
// "Standard Combo Proration"): the first hit of a combo does full damage, each later hit 6 % less, never below 15 %.
// The numbers are the draft's proposal, not measured from the game; they are applied only with TOX2_COMBO_SCALING=1.
inline constexpr std::uint32_t kComboStepPercent = 6u;
inline constexpr std::uint32_t kComboFloorPercent = 15u;

// Damage percent for the hit that brings the combo to `hits` (the game's own hit counter). 0 or 1 hit: full damage.
constexpr std::uint32_t comboDamagePercent(std::uint32_t hits) {
    if (hits <= 1u) return 100u;
    const std::uint32_t cut = (hits - 1u) * kComboStepPercent;
    return cut >= 100u - kComboFloorPercent ? kComboFloorPercent : 100u - cut;
}

// Local VS: TP back for the fighter being comboed, in tenths of a percent of their max TP: 3 % on the first hit, 0.5 %
// less on each later hit, never below 0.5 %. Decided 2026-12-19 (TP back that shrinks); the numbers are a proposal.
inline constexpr std::uint32_t kComboTpFirstPermille = 30u;
inline constexpr std::uint32_t kComboTpStepPermille = 5u;
inline constexpr std::uint32_t kComboTpFloorPermille = 5u;

constexpr std::uint32_t comboTpPermille(std::uint32_t hits) {
    if (hits <= 1u) return kComboTpFirstPermille;
    const std::uint32_t cut = (hits - 1u) * kComboTpStepPermille;
    return cut >= kComboTpFirstPermille - kComboTpFloorPermille ? kComboTpFloorPermille : kComboTpFirstPermille - cut;
}

// HP after a hit that took `before - after`, with that damage scaled to `percent`. HP stays at least 1, since HP alone
// may not lift a KO, and a hit costs at least 1 HP; a hit the game made a KO (after == 0) is left as it is.
constexpr std::uint32_t scaledHpAfterHit(std::uint32_t before, std::uint32_t after, std::uint32_t percent) {
    if (after == 0u || after >= before || percent >= 100u) return after;
    std::uint64_t damage = std::uint64_t{before - after} * percent / 100u;
    if (damage == 0u) damage = 1u;  // a hit still costs at least 1 HP
    return damage >= before ? 1u : before - static_cast<std::uint32_t>(damage);
}

}  // namespace tox2
