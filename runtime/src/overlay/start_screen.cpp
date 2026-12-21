#include "overlay/start_screen.h"

#include <algorithm>
#include <array>
#include <cfloat>

#include "imgui.h"

namespace tox2 {
namespace {

constexpr float kBaseFontSize = 13.0f;  // the overlay's font size before DPI scaling
constexpr float kPanelWidth = 560.0f;   // in base units, like the mockup's 520 px plus room for the larger text

constexpr ImU32 rgba(int r, int g, int b, float a = 1.0f) {
    return IM_COL32(r, g, b, static_cast<int>(a * 255.0f + 0.5f));
}

struct Card {
    GameMode mode;
    const char* title;
    const char* badge;
    ImU32 title_color;
    ImU32 badge_color;
    ImU32 badge_text;
    ImU32 border;
    ImU32 fill;
    const char* text;
};

constexpr std::array<Card, 2> kCards = {{
        {GameMode::Vanilla, "Tales of Xillia 2", "VANILLA", rgba(0x7f, 0xb2, 0xff), rgba(0x7f, 0xb2, 0xff),
         rgba(0x13, 0x08, 0x26), rgba(0x7f, 0xb2, 0xff), rgba(0x7f, 0xb2, 0xff, 0.06f),
         "The story game from your Japanese disc, fully translated from Japanese to English, DLC included. F2 opens a "
         "trainer: all items, and any character in your party."},
        {GameMode::Versus, "Tales of Xillia 2", "VERSUS", rgba(0xff, 0xd9, 0x4d), rgba(0xe7, 0x54, 0x80),
         rgba(0xff, 0xff, 0xff), rgba(0xe7, 0x54, 0x80), rgba(0xe6, 0x54, 0x80, 0.07f),
         "The PvP mod on your Japanese disc, also fully translated to English, DLC included. In a battle, F3 starts a "
         "1v1 duel between two controllers. F2 opens the Versus menu with the rules and a trainer for extra options."},
}};

constexpr ImU32 kGold = rgba(0xf0, 0xb4, 0x29);
constexpr ImU32 kWarning = rgba(0xff, 0xb3, 0x47);

constexpr const char* kFanNotice = "Unofficial fan project. Not made or endorsed by Bandai Namco.";
// Pad input during the boot logos can freeze the game (see openPadBootGate in hle/hle.h).
constexpr const char* kLogoWarning =
        "Don't skip the opening logos: pressing buttons while they play can freeze the game.";
constexpr ImU32 kBannerGold = rgba(0xff, 0xd9, 0x4d);

// The default font has no bold face; the text drawn twice, one pixel apart, stands in for it.
void boldText(ImDrawList* draw, float size, ImVec2 at, ImU32 color, const char* text) {
    draw->AddText(ImGui::GetFont(), size, at, color, text);
    draw->AddText(ImGui::GetFont(), size, ImVec2(at.x + 1.0f, at.y), color, text);
}

ImVec2 textSize(float size, const char* text, float wrap = 0.0f) {
    return ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, wrap, text);
}

// One line centred in [left, right] at `y`; returns the y below it.
float centredLine(ImDrawList* draw, float size, float left, float right, float y, ImU32 color, const char* text,
                  bool bold) {
    const ImVec2 extent = textSize(size, text);
    const ImVec2 at(left + (right - left - extent.x) * 0.5f, y);
    if (bold) {
        boldText(draw, size, at, color, text);
    } else {
        draw->AddText(ImGui::GetFont(), size, at, color, text);
    }
    return y + extent.y;
}

}  // namespace

std::optional<GameMode> drawStartScreen(int& highlighted, bool confirm) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float font = ImGui::GetFontSize();
    const float unit = font / kBaseFontSize;
    const float pad = 14.0f * unit;
    const float width = std::min(kPanelWidth * unit, viewport->Size.x - 2.0f * pad);

    // The whole screen belongs to the start screen: a dimmed backdrop under a window without decoration.
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.024f, 0.125f, 0.82f));
    ImGui::Begin("##startscreen", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImDrawList* draw = ImGui::GetWindowDrawList();

    // Heights first, so the panel can be centred.
    const float banner_size = font * 1.35f;
    const float title_size = font * 1.1f;
    const float small_size = font * 0.9f;
    const float card_inner = width - 2.0f * pad - 2.0f * 12.0f * unit;
    std::array<float, kCards.size()> card_heights{};
    for (std::size_t i = 0; i < kCards.size(); ++i) {
        card_heights[i] = 10.0f * unit + textSize(title_size, kCards[i].title).y + 4.0f * unit +
                          textSize(font, kCards[i].text, card_inner).y + 10.0f * unit;
    }
    const float header = banner_size + 2.0f * unit + font + small_size + 8.0f * unit;
    const float notice_inner = width - 2.0f * pad - 2.0f * 10.0f * unit;
    const float notice_height = 7.0f * unit + textSize(small_size, kFanNotice, notice_inner).y + 3.0f * unit +
                                textSize(small_size, kLogoWarning, notice_inner).y + 7.0f * unit;
    const float height = pad + header + 12.0f * unit + notice_height + 12.0f * unit + card_heights[0] + 10.0f * unit +
                         card_heights[1] + 10.0f * unit + small_size + 4.0f * unit + small_size + pad;
    const ImVec2 from(viewport->Pos.x + (viewport->Size.x - width) * 0.5f,
                      viewport->Pos.y + std::max(pad, (viewport->Size.y - height) * 0.5f));
    const ImVec2 to(from.x + width, from.y + height);
    const float rounding = 10.0f * unit;

    // Panel: violet gradient from top to bottom inside a gold frame.
    const ImU32 top = rgba(0x25, 0x12, 0x44);
    const ImU32 bottom = rgba(0x13, 0x08, 0x26);
    draw->AddRectFilled(from, to, bottom, rounding);
    draw->AddRectFilledMultiColor(ImVec2(from.x, from.y + rounding), ImVec2(to.x, to.y - rounding), top, top, bottom,
                                  bottom);
    draw->AddRectFilled(from, ImVec2(to.x, from.y + rounding * 2.0f), top, rounding, ImDrawFlags_RoundCornersTop);
    draw->AddRect(from, to, kGold, rounding, 0, 2.0f * unit);

    // Header.
    const float left = from.x + pad;
    const float right = to.x - pad;
    float y = from.y + pad;
    y = centredLine(draw, banner_size, left, right, y, kBannerGold, "T A L E S   O F   X I L L I A   2", true);
    y += 2.0f * unit;
    y = centredLine(draw, font, left, right, y, IM_COL32_WHITE, "Which game do you want to play?", false);
    y = centredLine(draw, small_size, left, right, y, rgba(0xb9, 0xa8, 0xd9), "Both use the same saves.", false);
    y += 8.0f * unit;
    draw->AddLine(ImVec2(left, y), ImVec2(right, y), rgba(0xf0, 0xb4, 0x29, 0.45f), 1.0f * unit);
    y += 12.0f * unit;

    // Notice: the fan project note and the warning about the boot logos.
    {
        const ImVec2 box_from(left, y);
        const ImVec2 box_to(right, y + notice_height);
        draw->AddRectFilled(box_from, box_to, rgba(0xff, 0xb3, 0x47, 0.08f), 6.0f * unit);
        draw->AddRect(box_from, box_to, rgba(0xff, 0xb3, 0x47, 0.6f), 6.0f * unit, 0, 1.0f * unit);
        const float text_left = left + 10.0f * unit;
        float notice_y = y + 7.0f * unit;
        draw->AddText(ImGui::GetFont(), small_size, ImVec2(text_left, notice_y), rgba(0xd8, 0xd2, 0xea), kFanNotice,
                      nullptr, notice_inner);
        notice_y += textSize(small_size, kFanNotice, notice_inner).y + 3.0f * unit;
        draw->AddText(ImGui::GetFont(), small_size, ImVec2(text_left, notice_y), kWarning, kLogoWarning, nullptr,
                      notice_inner);
        draw->AddText(ImGui::GetFont(), small_size, ImVec2(text_left + 1.0f, notice_y), kWarning, kLogoWarning, nullptr,
                      notice_inner);
        y = box_to.y + 12.0f * unit;
    }

    // Cards. The highlighted one gets the gold frame of the mockup's Versus card.
    std::optional<GameMode> picked;
    for (std::size_t i = 0; i < kCards.size(); ++i) {
        const Card& card = kCards[i];
        const ImVec2 card_from(left, y);
        const ImVec2 card_to(right, y + card_heights[i]);
        ImGui::SetCursorScreenPos(card_from);
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::InvisibleButton("card", ImVec2(card_to.x - card_from.x, card_to.y - card_from.y))) {
            highlighted = static_cast<int>(i);
            picked = card.mode;
        }
        ImGui::PopID();
        if (ImGui::IsItemHovered()) highlighted = static_cast<int>(i);
        const bool lit = highlighted == static_cast<int>(i);
        const float card_rounding = 8.0f * unit;
        draw->AddRectFilled(card_from, card_to, card.fill, card_rounding);
        if (lit) draw->AddRectFilled(card_from, card_to, rgba(0xff, 0xff, 0xff, 0.04f), card_rounding);
        draw->AddRect(card_from, card_to, lit ? kGold : card.border, card_rounding, 0, (lit ? 2.0f : 1.0f) * unit);

        const float text_left = card_from.x + 12.0f * unit;
        float card_y = card_from.y + 10.0f * unit;
        boldText(draw, title_size, ImVec2(text_left, card_y), card.title_color, card.title);
        const ImVec2 title_extent = textSize(title_size, card.title);
        const ImVec2 badge_extent = textSize(small_size, card.badge);
        const ImVec2 badge_from(text_left + title_extent.x + 8.0f * unit,
                                card_y + (title_extent.y - badge_extent.y) * 0.5f - 1.0f * unit);
        const ImVec2 badge_to(badge_from.x + badge_extent.x + 12.0f * unit,
                              badge_from.y + badge_extent.y + 2.0f * unit);
        draw->AddRectFilled(badge_from, badge_to, card.badge_color, 4.0f * unit);
        boldText(draw, small_size, ImVec2(badge_from.x + 6.0f * unit, badge_from.y + 1.0f * unit), card.badge_text,
                 card.badge);
        card_y += title_extent.y + 4.0f * unit;
        draw->AddText(ImGui::GetFont(), font, ImVec2(text_left, card_y), rgba(0xd8, 0xd2, 0xea), card.text, nullptr,
                      card_inner);
        y = card_to.y + 10.0f * unit;
    }

    y = centredLine(draw, small_size, left, right, y, rgba(0x8f, 0x7f, 0xb8),
                    "Same saves \xc2\xb7 same DLC \xc2\xb7 pick your mode", false);
    y += 4.0f * unit;
    centredLine(draw, small_size, left, right, y, rgba(0xb9, 0xa8, 0xd9),
                "D-pad or stick to choose \xc2\xb7 Cross to confirm \xc2\xb7 or click a card", false);

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    if (!picked && confirm) picked = kCards[highlighted == 0 ? 0 : 1].mode;
    return picked;
}

}  // namespace tox2
