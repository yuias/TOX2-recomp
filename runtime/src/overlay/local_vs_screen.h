#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "imgui.h"
#include "overlay/local_vs_model.h"

namespace tox2 {

// Large fonts for the screen; either may be null, then ImGui's default font is used.
struct LocalVsFonts {
    ImFont* regular = nullptr;
    ImFont* bold = nullptr;
    ImFont* title = nullptr;  // page titles (Cinzel); null: bold
};

// The Local VS character select, full screen: P1's half on the left, P2's on the right, each driven by its own
// pad. `rounds_to_win` sets the subtitle's "Best of N". `status` is a line under the halves (an error from applying the
// picks), empty for none. `enter` and `back` name the buttons that confirm and go back. Sized for the screen height
// (laid out at 1080p and scaled). Between ImGui::NewFrame and ImGui::Render.
// `rounds_to_win` 0 is training.
void drawLocalVsScreen(const LocalVsModel& model, std::uint32_t rounds_to_win, const std::string& status,
                       std::string_view enter, std::string_view back, const LocalVsFonts& fonts);

// The match rules page before the character select, drawn like the Local VS screen; either pad drives it.
// Between ImGui::NewFrame and ImGui::Render.
// One player's half of the arte select: the fighter, Ludger's weapon tabs (empty for everyone else), the arte on each
// arte button direction with its TP cost (0 TP and an empty name: no arte), the selected row (tabs first when shown,
// then the four directions) and whether the player is ready.
struct ArteSelectHalf {
    std::string fighter;
    std::vector<std::string> tabs;
    int tab = 0;
    std::array<std::string, 8> slots;  // four arte button directions, then four right stick shortcuts
    std::array<int, 8> tp{};
    int row = 0;
    bool ready = false;
};
// The arte select between the fighters and the match: each player sets the artes on their arte button.
void drawArteSelect(const std::array<ArteSelectHalf, 2>& halves, std::string_view enter, std::string_view back,
                    const LocalVsFonts& fonts);
// The Training settings page (Select held in a Training duel): `rows` as label and value (empty value: an action
// row), `row` the selected one.
void drawTrainingMenu(const std::vector<std::pair<std::string, std::string>>& rows, int row, std::string_view enter,
                      std::string_view back, const LocalVsFonts& fonts);
// The Local VS rounds prompt shown before the fighters: Best of 5 (row 0, the default) or Best of 3 (row 1).
void drawRoundsPrompt(int row, std::string_view enter, std::string_view back, const LocalVsFonts& fonts);
void drawLocalVsRules(const LocalVsRules& rules, std::string_view enter, std::string_view back,
                      const LocalVsFonts& fonts);

// The training setup page, drawn like the rules page; either pad drives it. Between ImGui::NewFrame and
// ImGui::Render.
void drawTrainingSetup(const TrainingSetup& setup, std::string_view enter, std::string_view back,
                       const LocalVsFonts& fonts);

// The Versus menu that replaces the Download Shop (Local VS, Online greyed out, Back), drawn like the Local VS
// screen. Between ImGui::NewFrame and ImGui::Render. in_field: opened with F6 in the field, where Back closes it.
void drawVersusEntryMenu(const VersusEntryMenu& menu, std::string_view enter, std::string_view back,
                         const LocalVsFonts& fonts, bool in_field = false);

}  // namespace tox2
