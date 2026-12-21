// The PvP menu shared between games: the themed window, the fighter pickers, Start/End and
// the rules. It knows nothing about any game; each game supplies a Backend that reads and changes its own
// battle state. Depends on Dear ImGui only, so a game's mod can compile it into its own module.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "imgui.h"

namespace pvp {

// A fighter a player can be given: a member of the player's party in battle.
struct Fighter {
    std::uint32_t slot = 0;  // the backend's own id for the member, passed back to it unchanged
    std::string name;        // "Ludger"; the backend chooses a fallback when the character is unknown
    std::uint32_t hp = 0;
    bool hp_known = false;
};

// RGBA, 0..1.
struct Color {
    float r, g, b, a;
};

// The menu's colors. The defaults are the Xillia 2 look from the player's mockup: a near-black to deep violet
// gradient, a gold frame and title, violet buttons with gold text, and gold ON toggles.
struct Theme {
    Color text{0.91f, 0.86f, 1.00f, 1.0f};
    Color text_disabled{0.58f, 0.50f, 0.70f, 1.0f};
    Color window_bg{0.02f, 0.01f, 0.03f, 0.96f};      // gradient start, top left
    Color window_bg_end{0.12f, 0.04f, 0.22f, 0.96f};  // gradient end, bottom right
    Color popup_bg{0.08f, 0.03f, 0.14f, 0.98f};
    Color border{1.00f, 0.82f, 0.12f, 0.90f};       // window frame
    Color frame_border{0.48f, 0.18f, 0.75f, 1.0f};  // buttons, pickers and sliders
    Color title{0.07f, 0.03f, 0.12f, 1.0f};
    Color title_active{0.16f, 0.04f, 0.29f, 1.0f};
    Color frame{0.16f, 0.04f, 0.29f, 1.0f};
    Color frame_hovered{0.24f, 0.08f, 0.44f, 1.0f};
    Color frame_active{0.31f, 0.11f, 0.54f, 1.0f};
    Color button{0.16f, 0.04f, 0.29f, 1.0f};
    Color button_hovered{0.24f, 0.08f, 0.44f, 1.0f};
    Color button_active{0.31f, 0.11f, 0.54f, 1.0f};
    Color button_text{1.00f, 0.82f, 0.12f, 1.0f};
    Color header{0.22f, 0.07f, 0.40f, 1.0f};
    Color header_hovered{0.30f, 0.11f, 0.52f, 1.0f};
    Color header_active{0.38f, 0.15f, 0.62f, 1.0f};
    Color table_header{0.16f, 0.04f, 0.29f, 1.0f};
    Color accent{1.00f, 0.82f, 0.12f, 1.0f};  // banner, check marks, slider grab
    Color subtitle{0.70f, 0.53f, 1.00f, 1.0f};
    Color toggle_on{1.00f, 0.82f, 0.12f, 1.0f};
    Color toggle_on_text{0.07f, 0.03f, 0.12f, 1.0f};
    bool banner_glow = true;  // a soft halo in the accent color behind the banner
    Color players[2] = {{0.30f, 0.72f, 0.98f, 1.0f}, {0.96f, 0.36f, 0.62f, 1.0f}};
};

class Backend {
public:
    virtual ~Backend() = default;

    virtual const char* windowTitle() const = 0;  // title bar, e.g. "Tales of Xillia 2 PvP"
    virtual const char* banner() const = 0;       // large heading in the accent color, e.g. "XILLIA 2"
    virtual const char* subtitle() const { return "-  VERSUS  -"; }
    virtual Theme theme() const { return Theme{}; }

    // A battle is running, so there are fighters to pick.
    virtual bool inBattle() const = 0;
    // The party members in battle, in slot order.
    virtual std::vector<Fighter> fighters() const = 0;
    // Fighters the controller pickers offer. Defaults to the battle's fighters; a game that can assign characters
    // outside battle lists its whole party here.
    virtual std::vector<Fighter> roster() const { return inBattle() ? fighters() : std::vector<Fighter>{}; }

    // player is 0 or 1. Setting the slot the other player has is ignored by the menu before it gets here.
    virtual std::uint32_t playerSlot(int player) const = 0;
    virtual void setPlayerSlot(int player, std::uint32_t slot) = 0;

    // Player 2's fighter is on the other side.
    virtual bool matchRunning() const = 0;
    // Start: enemies out of the way, the other members sidelined, player 2's fighter hostile, HP refilled.
    virtual void startMatch() = 0;
    // End: everything back as the game had it.
    virtual void endMatch() = 0;
    // Something End would undo is on.
    virtual bool anythingActive() const = 0;

    // HP limit; 0 for none. Setting one refills every fighter still standing to it.
    virtual std::uint32_t hpLimit() const = 0;
    virtual void setHpLimit(std::uint32_t limit) = 0;
    virtual void refillHp() = 0;
    // Upper end of the HP slider and the bar's full mark without a limit.
    virtual std::uint32_t maxHp() const { return 9999; }
    // The Rules section draws the HP limit row. A game that shows it somewhere else (an in-battle HUD) returns false.
    virtual bool hpLimitInMenu() const { return true; }
    // The menu draws the 1v1 Match row. A game that starts the match elsewhere (a key, a HUD) returns false.
    virtual bool matchInMenu() const { return true; }

    virtual bool freezeEnemies() const = 0;
    virtual void setFreezeEnemies(bool freeze) = 0;
    virtual bool sideline() const = 0;
    virtual void setSideline(bool sideline) = 0;
    // False hides the Freeze Enemies and Solo Duel switches (a mode that sets both itself).
    virtual bool showDuelSwitches() const { return true; }

    // The match controls (Start/End, freeze, sideline) work in this game. A backend still being researched
    // returns false: they are drawn disabled with the reason below.
    virtual bool matchSupported() const { return true; }
    virtual const char* matchUnsupportedReason() const { return ""; }

    // Game-specific rules, drawn as more rows at the end of the Rules section (use rowLabel and toggle).
    virtual void drawRules(const Theme& theme) { (void)theme; }

    // Game-specific switches and debug views, drawn inside the menu's collapsed "Advanced" section.
    virtual void drawAdvanced() {}
};

// A row's label; the row's control follows on the same line at a fixed column. For Backend::drawRules.
void rowLabel(const char* label);
// An ON/OFF button in the theme's toggle colors; returns true when clicked. `id` must be unique in the window.
bool toggle(const Theme& theme, const char* id, bool on);
// A small button of a row of options, drawn like an ON toggle when it is the chosen one; returns true when clicked.
bool choice(const Theme& theme, const char* label, bool chosen);

// Draws the menu window in its own style. `scale` is the UI scale (font size / base size); the window opens at
// (x, y) the first time.
void drawWindow(Backend& backend, float scale, float x, float y);

// Draws a themed window's background from `min` to `max` in place of the gradient; false to keep the gradient.
using BackgroundHook = bool (*)(ImDrawList* draw, ImVec2 min, ImVec2 max);
inline BackgroundHook g_background_hook = nullptr;

// The same themed window, gradient and banner around other contents, for a game's own menus in the menu's look.
void drawThemedWindow(const char* title, const char* banner, const char* subtitle, const Theme& theme, float scale,
                      float x, float y, const std::function<void(const Theme&)>& body);
// Without the banner: `contents` draws everything inside the frame.
void drawThemedWindow(const char* title, const Theme& theme, float scale, float x, float y,
                      const std::function<void(const Theme&)>& contents);

}  // namespace pvp
