#include "pvp_menu/pvp_menu.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <iterator>
#include <utility>

#include "imgui.h"

namespace pvp {
namespace {

ImVec4 toImVec4(const Color& color) { return ImVec4(color.r, color.g, color.b, color.a); }

const Fighter* findFighter(const std::vector<Fighter>& fighters, std::uint32_t slot) {
    for (const Fighter& fighter : fighters) {
        if (fighter.slot == slot) return &fighter;
    }
    return nullptr;
}

std::string fighterName(const std::vector<Fighter>& fighters, std::uint32_t slot) {
    const Fighter* fighter = findFighter(fighters, slot);
    if (fighter != nullptr) return fighter->name;
    char text[24];
    std::snprintf(text, sizeof(text), "Member %u", slot + 1);
    return text;
}

// Fighter picker for one player: every fighter but the other player's.
void fighterCombo(Backend& backend, const std::vector<Fighter>& fighters, int player) {
    const std::uint32_t current = backend.playerSlot(player);
    const std::uint32_t other = backend.playerSlot(1 - player);
    const std::string preview = fighterName(fighters, current);
    char id[16];
    std::snprintf(id, sizeof(id), "##player%d", player);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
    if (!ImGui::BeginCombo(id, preview.c_str())) return;
    for (const Fighter& fighter : fighters) {
        if (fighter.slot == other) continue;
        if (ImGui::Selectable(fighter.name.c_str(), fighter.slot == current))
            backend.setPlayerSlot(player, fighter.slot);
    }
    ImGui::EndCombo();
}

// Text centred on the current line, optionally with a halo: the text drawn a few times around its place in a
// faint copy of its color first.
void centredText(const char* text, const ImVec4& color, bool glow) {
    const float x = ImGui::GetCursorPosX() +
                    std::max(0.0f, (ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(text).x) * 0.5f);
    if (glow) {
        const ImVec2 at(ImGui::GetWindowPos().x + x - ImGui::GetScrollX(), ImGui::GetCursorScreenPos().y);
        const float r = ImGui::GetFontSize() * 0.08f;
        const ImU32 halo = ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, 0.18f));
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (const ImVec2 d : {ImVec2(-r, 0), ImVec2(r, 0), ImVec2(0, -r), ImVec2(0, r), ImVec2(-r, -r), ImVec2(r, r),
                               ImVec2(-r, r), ImVec2(r, -r)}) {
            draw->AddText(ImVec2(at.x + d.x * 2.0f, at.y + d.y * 2.0f), halo, text);
        }
    }
    ImGui::SetCursorPosX(x);
    ImGui::TextColored(color, "%s", text);
}

// The gradient behind the window and the banner with its subtitle, shared by every themed window.
void drawBanner(const Theme& theme, const char* banner, const char* subtitle) {
    // Background gradient, under everything drawn after it; the host may draw its own frame instead.
    if (!(g_background_hook != nullptr &&
          g_background_hook(ImGui::GetWindowDrawList(), ImGui::GetWindowPos(),
                            ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x,
                                   ImGui::GetWindowPos().y + ImGui::GetWindowSize().y)))) {
        const ImVec2 from = ImGui::GetWindowPos();
        const ImVec2 to(from.x + ImGui::GetWindowSize().x, from.y + ImGui::GetWindowSize().y);
        const ImU32 start = ImGui::GetColorU32(toImVec4(theme.window_bg));
        const ImU32 end = ImGui::GetColorU32(toImVec4(theme.window_bg_end));
        const ImVec4 mid4(
                (theme.window_bg.r + theme.window_bg_end.r) * 0.5f, (theme.window_bg.g + theme.window_bg_end.g) * 0.5f,
                (theme.window_bg.b + theme.window_bg_end.b) * 0.5f, (theme.window_bg.a + theme.window_bg_end.a) * 0.5f);
        const ImU32 mid = ImGui::GetColorU32(mid4);
        ImGui::GetWindowDrawList()->AddRectFilledMultiColor(from, to, start, mid, end, mid);
    }

    // Banner and subtitle.
    ImGui::SetWindowFontScale(1.7f);
    centredText(banner, toImVec4(theme.accent), theme.banner_glow);
    ImGui::SetWindowFontScale(0.85f);
    centredText(subtitle, toImVec4(theme.subtitle), false);
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
}

void drawContents(Backend& backend) {
    const Theme theme = backend.theme();
    const bool in_battle = backend.inBattle();
    const bool running = backend.matchRunning();
    drawBanner(theme, backend.banner(), backend.subtitle());

    // Fighters.
    const std::vector<Fighter> roster = backend.roster();
    for (int player = 0; player < 2; player++) {
        rowLabel(player == 0 ? "P1 Fighter" : "P2 Fighter");
        fighterCombo(backend, roster, player);
    }

    // Match.
    const bool match_supported = backend.matchSupported();
    if (backend.matchInMenu()) {
        ImGui::BeginDisabled(!match_supported || (!in_battle && !running));
        rowLabel("1v1 Match");
        if (toggle(theme, "match", running)) {
            if (running) {
                backend.endMatch();
            } else {
                backend.startMatch();
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (!match_supported) {
            ImGui::TextDisabled("%s", backend.matchUnsupportedReason());
        } else if (!in_battle) {
            ImGui::TextDisabled("start a battle first");
        } else if (running) {
            ImGui::TextColored(toImVec4(theme.accent), "Fighting");
        } else {
            ImGui::TextDisabled("ready");
        }
    }

    // Rules.
    ImGui::SeparatorText("Rules");
    if (backend.hpLimitInMenu()) {
        int hp_limit = static_cast<int>(backend.hpLimit());
        rowLabel("HP Limit");
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        if (ImGui::SliderInt("##hp", &hp_limit, 0, static_cast<int>(backend.maxHp()), hp_limit == 0 ? "off" : "%d",
                             ImGuiSliderFlags_AlwaysClamp)) {
            backend.setHpLimit(static_cast<std::uint32_t>(hp_limit));
        }
        ImGui::SetCursorPosX(ImGui::GetFontSize() * 10.0f + ImGui::GetStyle().WindowPadding.x);
        for (const std::uint32_t preset : {0u, 1000u, 3000u, 5000u}) {
            char label[16];
            std::snprintf(label, sizeof(label), preset == 0 ? "Off##hp" : "%u##hp", preset);
            if (preset != 0) ImGui::SameLine();
            if (ImGui::SmallButton(label)) backend.setHpLimit(preset);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(backend.hpLimit() == 0);
        if (ImGui::SmallButton("Refill")) backend.refillHp();
        ImGui::EndDisabled();
    }
    if (backend.showDuelSwitches()) {
        ImGui::BeginDisabled(!match_supported);
        rowLabel("Freeze Enemies");
        if (toggle(theme, "freeze", backend.freezeEnemies())) backend.setFreezeEnemies(!backend.freezeEnemies());
        rowLabel("Solo Duel");
        if (toggle(theme, "solo", backend.sideline())) backend.setSideline(!backend.sideline());
        ImGui::SameLine();
        ImGui::TextDisabled("others step aside");
        ImGui::EndDisabled();
    }
    backend.drawRules(theme);

    ImGui::Spacing();
    if (ImGui::CollapsingHeader("Advanced")) backend.drawAdvanced();
}

}  // namespace

// The label of a row; the row's control follows on the same line at a fixed column.
void rowLabel(const char* label) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetFontSize() * 10.0f);
}

// An ON/OFF button; returns true when clicked.
bool toggle(const Theme& theme, const char* id, bool on) {
    if (on) {
        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(theme.toggle_on));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(theme.toggle_on));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, toImVec4(theme.toggle_on));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(theme.toggle_on_text));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(theme.button_text));
    }
    char label[48];
    std::snprintf(label, sizeof(label), "%s##%s", on ? "ON" : "OFF", id);
    const bool clicked = ImGui::Button(label, ImVec2(ImGui::GetFontSize() * 3.5f, 0.0f));
    ImGui::PopStyleColor(on ? 4 : 1);
    return clicked;
}

bool choice(const Theme& theme, const char* label, bool chosen) {
    if (chosen) {
        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(theme.toggle_on));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(theme.toggle_on));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, toImVec4(theme.toggle_on));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(theme.toggle_on_text));
    }
    const bool clicked = ImGui::SmallButton(label);
    if (chosen) ImGui::PopStyleColor(4);
    return clicked;
}

void drawWindow(Backend& backend, float scale, float x, float y) {
    drawThemedWindow(backend.windowTitle(), backend.theme(), scale, x, y,
                     [&backend](const Theme&) { drawContents(backend); });
}

void drawThemedWindow(const char* title, const char* banner, const char* subtitle, const Theme& theme, float scale,
                      float x, float y, const std::function<void(const Theme&)>& body) {
    drawThemedWindow(title, theme, scale, x, y, [&](const Theme& t) {
        drawBanner(t, banner, subtitle);
        body(t);
    });
}

void drawThemedWindow(const char* title, const Theme& theme, float scale, float x, float y,
                      const std::function<void(const Theme&)>& contents) {
    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_FirstUseEver);
    // The game's look, pushed around this window alone so the host's other windows keep their style.
    const Color title_collapsed{theme.title.r, theme.title.g, theme.title.b, 0.8f};
    const Color separator{theme.border.r, theme.border.g, theme.border.b, 0.45f};
    const Color slider_grab{theme.accent.r * 0.92f, theme.accent.g * 0.88f, theme.accent.b * 0.85f, 1.0f};
    const std::pair<ImGuiCol, ImVec4> colors[] = {
            {ImGuiCol_Text, toImVec4(theme.text)},
            {ImGuiCol_TextDisabled, toImVec4(theme.text_disabled)},
            {ImGuiCol_WindowBg, toImVec4(theme.window_bg)},  // under the gradient drawn in drawContents
            {ImGuiCol_PopupBg, toImVec4(theme.popup_bg)},
            {ImGuiCol_Border, toImVec4(theme.border)},
            {ImGuiCol_TitleBg, toImVec4(theme.title)},
            {ImGuiCol_TitleBgActive, toImVec4(theme.title_active)},
            {ImGuiCol_TitleBgCollapsed, toImVec4(title_collapsed)},
            {ImGuiCol_FrameBg, toImVec4(theme.frame)},
            {ImGuiCol_FrameBgHovered, toImVec4(theme.frame_hovered)},
            {ImGuiCol_FrameBgActive, toImVec4(theme.frame_active)},
            {ImGuiCol_Button, toImVec4(theme.button)},
            {ImGuiCol_ButtonHovered, toImVec4(theme.button_hovered)},
            {ImGuiCol_ButtonActive, toImVec4(theme.button_active)},
            {ImGuiCol_Header, toImVec4(theme.header)},
            {ImGuiCol_HeaderHovered, toImVec4(theme.header_hovered)},
            {ImGuiCol_HeaderActive, toImVec4(theme.header_active)},
            {ImGuiCol_CheckMark, toImVec4(theme.accent)},
            {ImGuiCol_SliderGrab, toImVec4(slider_grab)},
            {ImGuiCol_SliderGrabActive, toImVec4(theme.accent)},
            {ImGuiCol_Separator, toImVec4(separator)},
            {ImGuiCol_TableHeaderBg, toImVec4(theme.table_header)},
            {ImGuiCol_TableRowBgAlt, ImVec4(1.0f, 1.0f, 1.0f, 0.04f)},
    };
    for (const auto& [index, color] : colors) ImGui::PushStyleColor(index, color);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 5.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 5.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 10.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 6.0f * scale));
    constexpr int kStyleVars = 8;
    const bool open = ImGui::Begin(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize);
    // The window frame is drawn by Begin in the gold border color; the controls inside get the frame border color,
    // and buttons their own text color.
    ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(theme.frame_border));
    ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(theme.text));
    if (open) contents(theme);
    ImGui::PopStyleColor(2);
    ImGui::End();
    ImGui::PopStyleVar(kStyleVars);
    ImGui::PopStyleColor(static_cast<int>(std::size(colors)));
}

}  // namespace pvp
