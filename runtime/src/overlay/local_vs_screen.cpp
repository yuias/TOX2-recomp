#include "overlay/local_vs_screen.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <format>
#include <string>
#include <vector>

#include "overlay/overlay_panels.h"

namespace tox2 {
namespace {

// The layout is Raven's mockup at 1920x1080, in pixels; everything is scaled by the screen height / 1080.
constexpr float kLayoutHeight = 1080.0f;
constexpr float kPanelWidth = 1240.0f;
constexpr float kPanelBorder = 5.0f;
constexpr float kPanelRounding = 22.0f;
constexpr float kPadTop = 44.0f, kPadSide = 52.0f, kPadBottom = 38.0f;
constexpr float kTitleSize = 58.0f, kTitleSpacing = 22.0f;
constexpr float kSubSize = 27.0f, kSubGap = 10.0f;
constexpr float kColumnsGap = 36.0f, kColumnGap = 30.0f;
constexpr float kCardBorder = 4.0f, kCardRounding = 16.0f;
constexpr float kCardPadTop = 26.0f, kCardPadSide = 30.0f, kCardPadBottom = 24.0f;
constexpr float kTagSize = 34.0f, kTagGap = 14.0f;
constexpr float kFaceRadius = 46.0f;
constexpr float kRowSize = 29.0f, kRowPadY = 9.0f, kRowPadX = 10.0f;
constexpr float kNoteSize = 23.0f, kNoteLine = 1.45f;
constexpr float kFootGap = 34.0f, kTestSize = 27.0f, kControlsSize = 23.0f, kControlsLine = 1.5f;

constexpr ImU32 rgba(int r, int g, int b, float a = 1.0f) {
    return IM_COL32(r, g, b, static_cast<int>(a * 255.0f + 0.5f));
}

constexpr ImU32 kPanelBg = rgba(38, 20, 84, 0.97f);
constexpr ImU32 kGold = rgba(0xff, 0xb6, 0x2e);
constexpr ImU32 kTitle = rgba(0xff, 0xd2, 0x3e);
constexpr ImU32 kTitleShadow = rgba(0x7a, 0x4d, 0x00);
constexpr ImU32 kSub = rgba(0xe8, 0xe2, 0xff);
constexpr ImU32 kCardBg = rgba(16, 8, 40, 0.65f);
constexpr ImU32 kFaceBg = rgba(16, 8, 40);
constexpr ImU32 kKey = rgba(0xcf, 0xc6, 0xf5);
constexpr ImU32 kNote = rgba(0xd9, 0xf2, 0xff);
constexpr ImU32 kReady = rgba(0xb9, 0xff, 0xce);
constexpr ImU32 kSelectedBg = rgba(0xff, 0xb6, 0x2e, 0.16f);
constexpr std::array<ImU32, 2> kPlayerColor = {rgba(0x37, 0xb6, 0xff), rgba(0xff, 0x5f, 0x9e)};

// Draws text in one of the screen's fonts at a layout size, scaled. Without a bold font, bold is the regular one
// drawn twice, one pixel apart.
class Painter {
public:
    Painter(ImDrawList* draw, const LocalVsFonts& fonts, float scale)
        : draw_(draw),
          regular_(fonts.regular != nullptr ? fonts.regular : ImGui::GetFont()),
          bold_(fonts.bold),
          title_(fonts.title),
          scale_(scale) {}

    float px(float layout) const { return layout * scale_; }

    float width(float size, const char* text, bool bold = false) const {
        return font(bold, size)->CalcTextSizeA(px(size), FLT_MAX, 0.0f, text).x;
    }

    void text(float size, ImVec2 at, ImU32 color, const char* text, bool bold = false) const {
        draw_->AddText(font(bold, size), px(size), at, color, text);
        if (bold && bold_ == nullptr) draw_->AddText(regular_, px(size), ImVec2(at.x + 1.0f, at.y), color, text);
    }

    // Centred between `left` and `right`; returns the y under the line.
    float centred(float size, float left, float right, float y, ImU32 color, const char* text, bool bold = false,
                  float line = 1.25f) const {
        this->text(size, ImVec2(left + (right - left - width(size, text, bold)) * 0.5f, y), color, text, bold);
        return y + px(size) * line;
    }

    ImDrawList* draw() const { return draw_; }

private:
    // Page titles (the title size) use the title font when there is one.
    ImFont* font(bool bold, float size = 0.0f) const {
        if (size >= kTitleSize && title_ != nullptr) return title_;
        return bold && bold_ != nullptr ? bold_ : regular_;
    }

    ImDrawList* draw_;
    ImFont* regular_;
    ImFont* bold_;
    ImFont* title_;
    float scale_;
};

// A page's panel: Raven's menu panel, or a gold-edged box without the art.
void panel(const Painter& p, ImVec2 from, ImVec2 to) {
    if (drawMenuPiece(p.draw(), MenuPiece::MenuPanel, from, to, p.px(1.0f))) return;
    p.draw()->AddRectFilled(from, to, kPanelBg, p.px(kPanelRounding));
    p.draw()->AddRect(from, to, kGold, p.px(kPanelRounding), 0, p.px(kPanelBorder));
}

// The selected row's highlight: Raven's row piece, or a gold-edged box without the art.
void litRow(const Painter& p, ImVec2 from, ImVec2 to, MenuPiece piece = MenuPiece::RowHighlight) {
    // The art has a cursor arrow at its left end: the row starts further left so the arrow clears the text.
    if (drawMenuPiece(p.draw(), piece, ImVec2(from.x - p.px(20.0f), from.y), to, p.px(1.0f))) return;
    p.draw()->AddRectFilled(from, to, kSelectedBg, p.px(8.0f));
    p.draw()->AddRect(from, to, kGold, p.px(8.0f), 0, p.px(3.0f));
}

float rowHeight() { return kRowSize * 1.25f + 2.0f * kRowPadY; }
float noteHeight() { return 2.0f * kNoteSize * kNoteLine + 12.0f; }

// A half's height in layout pixels: every fighter has the Version row and its two explanation lines.
float cardHeight(const PlayerPick& pick, const WeaponOption* weapon) {
    (void)pick;
    // Character, Level, Version, Control, Ready, plus the weapon.
    const float rows = 5.0f + (weapon != nullptr ? 1.0f : 0.0f);
    return kCardPadTop + kTagSize * 1.2f + kTagGap + rowHeight() * rows + noteHeight() + kCardPadBottom;
}

// One player's card: the rows, the cursor and the Ready state.
void drawCard(const Painter& p, const PlayerPick& pick, const WeaponOption* weapon, int player, ImVec2 from,
              float width, float height, const std::string& cancel_hint) {
    ImDrawList* draw = p.draw();
    const ImU32 color = kPlayerColor[player];
    const ImVec2 to(from.x + width, from.y + p.px(height));
    if (!drawMenuPiece(draw, pick.ready ? MenuPiece::CardReady : MenuPiece::CardNormal, from, to, p.px(1.0f))) {
        draw->AddRectFilled(from, to, kCardBg, p.px(kCardRounding));
        draw->AddRect(from, to, pick.ready ? kReady : color, p.px(kCardRounding), 0, p.px(kCardBorder));
    }

    struct Row {
        SelectRow row;
        std::string key;
        std::string value;
    };
    std::vector<Row> rows;
    rows.push_back({SelectRow::Character, "Character", characterName(pick.character)});
    rows.push_back({SelectRow::Level, "Level", std::format("{}", pick.level())});
    if (weapon != nullptr) {
        rows.push_back({SelectRow::Weapon, "Weapon", pick.weapon_matched ? weapon->name + " (matched)" : weapon->name});
    }
    rows.push_back({SelectRow::Variant, "Version", characterVersionName(pick.character, pick.version)});
    rows.push_back({SelectRow::Control, "Control", controlModeName(pick.control)});
    rows.push_back({SelectRow::Ready, pick.ready ? "READY" : "Ready", pick.ready ? cancel_hint : ""});

    const float left = from.x + p.px(kCardPadSide);
    const float right = to.x - p.px(kCardPadSide);
    float y = from.y + p.px(kCardPadTop);
    p.text(kTagSize, ImVec2(left, y), color, player == 0 ? "P1" : "P2", true);
    // The character's portrait, as a medallion on the card's top edge so the rows keep their places. P2's face is
    // mirrored so the two face each other.
    {
        const ImVec2 centre(right - p.px(kFaceRadius), from.y + p.px(kCardPadTop * 0.5f));
        if (versusFaceLoaded(pick.character)) {
            draw->AddCircleFilled(centre, p.px(kFaceRadius + 6.0f), kFaceBg);
            drawFaceDisc(draw, centre, p.px(kFaceRadius), pick.character, player == 1);
            draw->AddCircle(centre, p.px(kFaceRadius + 2.0f), pick.ready ? kReady : color, 0, p.px(kCardBorder));
            draw->AddCircle(centre, p.px(kFaceRadius + 5.0f), kGold, 0, p.px(2.0f));
        }
    }
    y += p.px(kTagSize * 1.2f + kTagGap);
    for (const Row& row : rows) {
        const bool lit = !pick.ready && pick.row == row.row;
        const ImVec2 row_from(left - p.px(kRowPadX), y);
        const ImVec2 row_to(right + p.px(kRowPadX), y + p.px(rowHeight()));
        if (lit) {
            litRow(p, row_from, row_to);
        }
        const float text_y = y + p.px(kRowPadY);
        const bool is_ready = row.row == SelectRow::Ready;
        const ImU32 key_color = is_ready ? kReady : (lit ? IM_COL32_WHITE : kKey);
        p.text(kRowSize, ImVec2(left, text_y), key_color, row.key.c_str(), lit || is_ready);
        if (!row.value.empty()) {
            // Arrows show that left and right change the value.
            const std::string shown = !is_ready && lit ? "<  " + row.value + "  >" : row.value;
            const ImU32 value_color = is_ready ? kReady : IM_COL32_WHITE;
            p.text(kRowSize, ImVec2(right - p.width(kRowSize, shown.c_str(), true), text_y), value_color, shown.c_str(),
                   true);
        }
        y += p.px(rowHeight());
        if (row.row == SelectRow::Variant) {
            // The chosen version, explained, so players know what they pick.
            float note_y = y + p.px(6.0f);
            for (const char* line : characterVersionDescription(pick.character, pick.version)) {
                p.text(kNoteSize, ImVec2(left, note_y), kNote, line);
                note_y += p.px(kNoteSize * kNoteLine);
            }
            y += p.px(noteHeight());
        }
    }
}

}  // namespace

void drawLocalVsScreen(const LocalVsModel& model, std::uint32_t rounds_to_win, const std::string& status,
                       std::string_view enter, std::string_view back, const LocalVsFonts& fonts) {
    const std::string rounds_line = rounds_to_win == 0
                                            ? std::string("Training: pick your fighter, then the opponent.")
                                            : std::format("Pick your fighter. Best of {}.", rounds_to_win * 2 - 1);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    // Fit the 1240 px panel into narrow windows too.
    const float scale = std::min(viewport->Size.y / kLayoutHeight, viewport->Size.x / (kPanelWidth + 2.0f * kPadSide));

    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.043f, 0.02f, 0.114f, 0.88f));
    ImGui::Begin("##localvs", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoInputs);
    const Painter p(ImGui::GetWindowDrawList(), fonts, scale);
    ImDrawList* draw = p.draw();

    const float card = std::max(cardHeight(model.pick(0), model.weapon(0)), cardHeight(model.pick(1), model.weapon(1)));
    const float height = kPadTop + kTitleSize * 1.15f + kSubGap + kSubSize * 1.25f + kColumnsGap + card + kFootGap +
                         kTestSize * 1.3f + 12.0f + 2.0f * kControlsSize * kControlsLine + kPadBottom;
    const ImVec2 from(viewport->Pos.x + (viewport->Size.x - p.px(kPanelWidth)) * 0.5f,
                      viewport->Pos.y + std::max(0.0f, (viewport->Size.y - p.px(height)) * 0.5f));
    const ImVec2 to(from.x + p.px(kPanelWidth), from.y + p.px(height));
    for (int i = 3; i >= 1; --i) {
        // A soft gold glow around the panel.
        const float grow = p.px(6.0f * static_cast<float>(i));
        draw->AddRect(ImVec2(from.x - grow, from.y - grow), ImVec2(to.x + grow, to.y + grow),
                      rgba(0xff, 0xb6, 0x2e, 0.07f), p.px(kPanelRounding) + grow, 0, p.px(6.0f));
    }
    panel(p, from, to);

    const float left = from.x + p.px(kPadSide);
    const float right = to.x - p.px(kPadSide);
    float y = from.y + p.px(kPadTop);

    // Title with wide letter spacing and a dark drop shadow.
    constexpr const char* kTitleText = "LOCAL VS";
    float title_width = 0.0f;
    for (const char* c = kTitleText; *c != '\0'; ++c) {
        const char glyph[2] = {*c, '\0'};
        title_width += p.width(kTitleSize, glyph, true) + p.px(kTitleSpacing);
    }
    title_width -= p.px(kTitleSpacing);
    float x = left + (right - left - title_width) * 0.5f;
    for (const char* c = kTitleText; *c != '\0'; ++c) {
        const char glyph[2] = {*c, '\0'};
        p.text(kTitleSize, ImVec2(x, y + p.px(2.0f)), kTitleShadow, glyph, true);
        p.text(kTitleSize, ImVec2(x, y), kTitle, glyph, true);
        x += p.width(kTitleSize, glyph, true) + p.px(kTitleSpacing);
    }
    y += p.px(kTitleSize * 1.15f + kSubGap);
    y = p.centred(kSubSize, left, right, y, kSub, rounds_line.c_str());
    y += p.px(kColumnsGap);

    // The pad names are lower case ("circle"); the screen writes them like the game's own help line.
    const auto capitalised = [](std::string_view name) {
        std::string text(name);
        if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') text[0] = static_cast<char>(text[0] - 'a' + 'A');
        return text;
    };
    const std::string back_name = capitalised(back);
    const std::string cancel_hint = back_name + ": cancel";

    const float gap = p.px(kColumnGap);
    const float card_width = (right - left - gap) * 0.5f;
    drawCard(p, model.pick(0), model.weapon(0), 0, ImVec2(left, y), card_width, card, cancel_hint);
    drawCard(p, model.pick(1), model.weapon(1), 1, ImVec2(left + card_width + gap, y), card_width, card, cancel_hint);
    y += p.px(card + kFootGap);

    const int seconds = model.secondsLeft(LocalVsModel::Clock::now());
    std::string headline;
    ImU32 headline_color = kGold;
    if (!status.empty()) {
        headline = status;
    } else if (seconds > 0) {
        headline = std::format("Starting in {}...  {} cancels", seconds, back_name);
        headline_color = kReady;
    } else if (std::ranges::any_of(std::array{0, 1}, [&model](int player) {
                   return model.pick(player).version == CharacterVersion::Chaos;
               })) {
        headline = "A player picked Chaos: the game's own ailment rules for both. Artes stay Balanced.";
    } else {
        headline = "Artes: set on the next page, after both players are ready.";
        headline_color = kSub;
    }
    y = p.centred(kTestSize, left, right, y, headline_color, headline.c_str(), true, 1.3f);
    y += p.px(12.0f);

    y = p.centred(kControlsSize, left, right, y, kSub,
                  "Each player uses their own controller. Up/down: row \xc2\xb7 left/right: change", false,
                  kControlsLine);
    const std::string buttons =
            std::format("{}: next / ready \xc2\xb7 {}: back, or leave from the top row \xc2\xb7 F6 closes",
                        capitalised(enter), back_name);
    p.centred(kControlsSize, left, right, y, kSub, buttons.c_str(), false, kControlsLine);

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

namespace {

// One row of a rows page: a label and its value, or a centred button (Continue) when `value` is empty.
struct PageRow {
    std::string label;
    std::string value;
    bool lit = false;
};

// The rules and training pages: a title, a line under it, the rows, a note on the selected row and the controls.
void drawRowsPage(const char* id, const char* title, const char* subtitle, const std::vector<PageRow>& rows,
                  std::string_view note, std::string_view enter, std::string_view back, const LocalVsFonts& fonts,
                  bool training = false) {
    constexpr float kRulesWidth = 900.0f;
    constexpr float kGap = 8.0f;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float rows_height = static_cast<float>(rows.size()) * (rowHeight() + kGap);
    const float height = kPadTop + kTitleSize * 1.15f + kSubGap + kSubSize * 1.25f + kColumnsGap + rows_height +
                         kFootGap + kNoteSize * kNoteLine + 12.0f + 2.0f * kControlsSize * kControlsLine + kPadBottom;
    // A long page (Training's) shrinks to fit the screen height, with a small margin.
    const float scale = std::min({viewport->Size.y / kLayoutHeight, viewport->Size.x / (kRulesWidth + 2.0f * kPadSide),
                                  viewport->Size.y * 0.96f / height});
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.043f, 0.02f, 0.114f, 0.88f));
    ImGui::Begin(id, nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoInputs);
    const Painter p(ImGui::GetWindowDrawList(), fonts, scale);
    ImDrawList* draw = p.draw();

    const ImVec2 from(viewport->Pos.x + (viewport->Size.x - p.px(kRulesWidth)) * 0.5f,
                      viewport->Pos.y + std::max(0.0f, (viewport->Size.y - p.px(height)) * 0.5f));
    const ImVec2 to(from.x + p.px(kRulesWidth), from.y + p.px(height));
    for (int i = 3; i >= 1; --i) {
        // A soft gold glow around the panel, as on the character select.
        const float grow = p.px(6.0f * static_cast<float>(i));
        draw->AddRect(ImVec2(from.x - grow, from.y - grow), ImVec2(to.x + grow, to.y + grow),
                      rgba(0xff, 0xb6, 0x2e, 0.07f), p.px(kPanelRounding) + grow, 0, p.px(6.0f));
    }
    panel(p, from, to);

    const float left = from.x + p.px(kPadSide);
    const float right = to.x - p.px(kPadSide);
    float y = from.y + p.px(kPadTop);
    p.centred(kTitleSize, left, right + p.px(3.0f), y + p.px(2.0f), kTitleShadow, title, true);
    y = p.centred(kTitleSize, left, right, y, kTitle, title, true, 1.15f) + p.px(kSubGap);
    y = p.centred(kSubSize, left, right, y, kSub, subtitle) + p.px(kColumnsGap);

    for (const PageRow& row : rows) {
        const bool lit = row.lit;
        const ImVec2 row_from(left, y);
        const ImVec2 row_to(right, y + p.px(rowHeight()));
        if (lit) {
            litRow(p, row_from, row_to);
        }
        const float text_y = y + p.px(kRowPadY);
        if (row.value.empty()) {
            p.centred(kRowSize, left, right, text_y, lit ? kReady : kKey, row.label.c_str(), true);
        } else {
            const float inset = p.px(kRowPadX + 10.0f);
            p.text(kRowSize, ImVec2(left + inset, text_y), lit ? IM_COL32_WHITE : kKey, row.label.c_str(), lit);
            const std::string& value = row.value;
            // Arrows show that left and right change the value.
            const std::string shown = lit ? "<  " + value + "  >" : value;
            p.text(kRowSize, ImVec2(right - inset - p.width(kRowSize, shown.c_str(), true), text_y), IM_COL32_WHITE,
                   shown.c_str(), true);
        }
        y += p.px(rowHeight() + kGap);
    }
    y += p.px(kFootGap - kGap);
    const std::string note_text(note);
    y = p.centred(kNoteSize, left, right, y, kNote, note_text.c_str(), false, kNoteLine) + p.px(12.0f);

    // The pad names are lower case ("circle"); the page writes them like the game's own help line.
    const auto capitalised = [](std::string_view name) {
        std::string text(name);
        if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') text[0] = static_cast<char>(text[0] - 'a' + 'A');
        return text;
    };
    y = p.centred(kControlsSize, left, right, y, kSub, "Either controller. Up/down: row \xc2\xb7 left/right: change",
                  false, kControlsLine);
    // The Training page sits over a running duel: its buttons pick a row and close the page.
    const std::string buttons =
            training ? std::format("{}: pick \xc2\xb7 {}: close", capitalised(enter), capitalised(back))
                     : std::format("{}: next \xc2\xb7 {}: leave \xc2\xb7 F6 closes", capitalised(enter),
                                   capitalised(back));
    p.centred(kControlsSize, left, right, y, kSub, buttons.c_str(), false, kControlsLine);

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

}  // namespace

void drawLocalVsRules(const LocalVsRules& rules, std::string_view enter, std::string_view back,
                      const LocalVsFonts& fonts) {
    std::vector<PageRow> rows;
    for (std::size_t i = 0; i < kRulesRowCount; ++i) {
        const auto row = static_cast<RulesRow>(i);
        rows.push_back({LocalVsRules::label(row), row == RulesRow::Continue ? std::string() : rules.valueText(row),
                        rules.row() == row});
    }
    drawRowsPage("##localvsrules", "RULES", "Set the match, then pick your fighters.", rows,
                 LocalVsRules::note(rules.row()), enter, back, fonts);
}

void drawArteSelect(const std::array<ArteSelectHalf, 2>& halves, std::string_view enter, std::string_view back,
                    const LocalVsFonts& fonts) {
    constexpr float kWidth = 1600.0f;
    constexpr float kGap = 8.0f;
    constexpr float kHalfGap = 40.0f;
    // The right stick order after Up follows the record's slots and is not confirmed in game yet.
    constexpr std::array<const char*, 8> kDirections = {
            "Neutral",         "Up", "Side", "Down", "Right stick Up", "Right stick Left", "Right stick Right",
            "Right stick Down"};
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float scale = std::min(viewport->Size.y / kLayoutHeight, viewport->Size.x / (kWidth + 2.0f * kPadSide));
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.043f, 0.02f, 0.114f, 0.88f));
    ImGui::Begin("##artes", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoInputs);
    const Painter p(ImGui::GetWindowDrawList(), fonts, scale);
    ImDrawList* draw = p.draw();
    constexpr float kRows = 10.0f;  // tabs, four directions, four shortcuts, ready
    const float height = kPadTop + kTitleSize * 1.15f + kSubGap + kSubSize * 1.25f + kColumnsGap + kRowSize * 1.6f +
                         kRows * (rowHeight() + kGap) + kFootGap + 2.0f * kControlsSize * kControlsLine + kPadBottom;
    const ImVec2 from(viewport->Pos.x + (viewport->Size.x - p.px(kWidth)) * 0.5f,
                      viewport->Pos.y + std::max(0.0f, (viewport->Size.y - p.px(height)) * 0.5f));
    const ImVec2 to(from.x + p.px(kWidth), from.y + p.px(height));
    panel(p, from, to);
    const float left = from.x + p.px(kPadSide);
    const float right = to.x - p.px(kPadSide);
    float y = from.y + p.px(kPadTop);
    y = p.centred(kTitleSize, left, right, y, kTitle, "ARTES", true, 1.15f) + p.px(kSubGap);
    y = p.centred(kSubSize, left, right, y, kSub,
                  "Mastered artes, with the Versus balance changes. Pick one per direction.") +
        p.px(kColumnsGap);
    const float half_width = (right - left - p.px(kHalfGap)) * 0.5f;
    for (int player = 0; player < 2; ++player) {
        const ArteSelectHalf& half = halves[static_cast<std::size_t>(player)];
        const float x0 = left + static_cast<float>(player) * (half_width + p.px(kHalfGap));
        const float x1 = x0 + half_width;
        float row_y = y;
        const std::string header = std::format("P{}  \xc2\xb7  {}", player + 1, half.fighter);
        p.text(kRowSize, ImVec2(x0, row_y),
               player == 0 ? IM_COL32(0x38, 0xbd, 0xf8, 0xff) : IM_COL32(0xff, 0x4f, 0x9a, 0xff), header.c_str(), true);
        row_y += p.px(kRowSize * 1.6f);
        const int first_slot_row = half.tabs.empty() ? 0 : 1;
        // Row 0 for Ludger: the weapon tabs, the active one lit.
        if (!half.tabs.empty()) {
            const float tab_width = (x1 - x0) / static_cast<float>(half.tabs.size());
            for (std::size_t t = 0; t < half.tabs.size(); ++t) {
                const ImVec2 a(x0 + tab_width * static_cast<float>(t) + p.px(4.0f), row_y);
                const ImVec2 b(a.x + tab_width - p.px(8.0f), row_y + p.px(rowHeight()));
                const bool active = static_cast<int>(t) == half.tab;
                if (!drawMenuPiece(draw, active ? MenuPiece::TabActive : MenuPiece::TabNormal, a, b, p.px(1.0f))) {
                    draw->AddRectFilled(a, b, active ? kSelectedBg : kPanelBg, p.px(8.0f));
                    draw->AddRect(a, b, active && half.row == 0 && !half.ready ? kGold : rgba(0x96, 0x7a, 0x3e, 1.0f),
                                  p.px(8.0f), 0, p.px(active ? 3.0f : 1.5f));
                } else if (active && half.row == 0 && !half.ready) {
                    draw->AddRect(a, b, kGold, p.px(8.0f), 0, p.px(2.0f));  // the tab row has the cursor
                }
                p.centred(kRowSize, a.x, b.x, row_y + p.px(kRowPadY), active ? IM_COL32_WHITE : kKey,
                          half.tabs[t].c_str(), active);
            }
        }
        row_y += p.px(rowHeight() + kGap);
        for (int slot = 0; slot < static_cast<int>(kDirections.size()); ++slot) {
            const bool lit = !half.ready && half.row == first_slot_row + slot;
            const ImVec2 a(x0, row_y);
            const ImVec2 b(x1, row_y + p.px(rowHeight()));
            if (lit) {
                litRow(p, a, b, MenuPiece::ArteRowHighlight);
            }
            const float text_y = row_y + p.px(kRowPadY);
            const float inset = p.px(kRowPadX);
            p.text(kRowSize, ImVec2(x0 + inset, text_y), lit ? IM_COL32_WHITE : kKey,
                   kDirections[static_cast<std::size_t>(slot)], lit);
            const std::string& name = half.slots[static_cast<std::size_t>(slot)];
            std::string value = name.empty() ? std::string("(empty)") : name;
            if (!name.empty()) value += std::format("   {} TP", half.tp[static_cast<std::size_t>(slot)]);
            if (lit) value = "<  " + value + "  >";
            p.text(kRowSize, ImVec2(x1 - inset - p.width(kRowSize, value.c_str(), true), text_y), IM_COL32_WHITE,
                   value.c_str(), true);
            row_y += p.px(rowHeight() + kGap);
        }
        p.centred(kRowSize, x0, x1, row_y + p.px(kRowPadY), half.ready ? kReady : kKey,
                  half.ready ? "READY" : "Press to ready", true);
    }
    y += p.px(kRowSize * 1.6f + kRows * (rowHeight() + kGap) + kFootGap);
    const auto capitalised = [](std::string_view name) {
        std::string text(name);
        if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') text[0] = static_cast<char>(text[0] - 'a' + 'A');
        return text;
    };
    y = p.centred(
            kControlsSize, left, right, y, kSub,
            "Up/down: row \xc2\xb7 left/right: change \xc2\xb7 L2/R2: loadout (kept for next time) \xc2\xb7 L1/R1: tab (Ludger: "
            "his weapons, swapped in battle with L1 + R1)",
            false, kControlsLine);
    const std::string buttons = std::format("{}: ready \xc2\xb7 {}: not ready, or back to the fighters",
                                            capitalised(enter), capitalised(back));
    p.centred(kControlsSize, left, right, y, kSub, buttons.c_str(), false, kControlsLine);
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

void drawTrainingMenu(const std::vector<std::pair<std::string, std::string>>& rows, int row, std::string_view enter,
                      std::string_view back, const LocalVsFonts& fonts) {
    std::vector<PageRow> page;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        page.push_back(PageRow{.label = rows[i].first, .value = rows[i].second, .lit = static_cast<int>(i) == row});
    }
    drawRowsPage("##trainingmenu", "TRAINING", "The fighters wait while this page is open.", page,
                 "Changes apply at once. Hold Select again or press back to close.", enter, back, fonts, true);
}

void drawRoundsPrompt(int row, std::string_view enter, std::string_view back, const LocalVsFonts& fonts) {
    const std::vector<PageRow> rows = {{"Best of 5", "first to 3 rounds", row == 0},
                                       {"Best of 3", "first to 2 rounds", row == 1}};
    drawRowsPage("##localvsrounds", "LOCAL VS", "How many rounds?", rows,
                 row == 0 ? "The standard match, as online." : "A shorter match.", enter, back, fonts);
}

void drawTrainingSetup(const TrainingSetup& setup, std::string_view enter, std::string_view back,
                       const LocalVsFonts& fonts) {
    std::vector<PageRow> rows;
    for (std::size_t i = 0; i < kTrainingRowCount; ++i) {
        const auto row = static_cast<TrainingRow>(i);
        rows.push_back({TrainingSetup::label(row), setup.valueText(row), setup.row() == row});
    }
    drawRowsPage("##training", "TRAINING", "Set the opponent, then pick both fighters.", rows, setup.note(), enter,
                 back, fonts);
}

void drawVersusEntryMenu(const VersusEntryMenu& menu, std::string_view enter, std::string_view back,
                         const LocalVsFonts& fonts, bool in_field) {
    constexpr float kMenuWidth = 760.0f;
    constexpr float kItemSize = 40.0f, kItemPadY = 14.0f, kItemGap = 10.0f, kHintSize = 23.0f;
    struct Item {
        VersusEntryRow row;
        const char* label;
        const char* note;
    };
    std::array<Item, kVersusEntryRowCount> items = {{
            {VersusEntryRow::LocalVs, "Local VS", "Two players, one PC: best of 5 or 3, then your fighters."},
            {VersusEntryRow::Training, "Training", "Practise against an opponent that stands, guards or fights."},
            {VersusEntryRow::Online, "Online", "Coming soon."},
            {VersusEntryRow::Back, "Back", "Return to the title."},
    }};
    if (in_field) items.back().note = "Close this menu.";

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float scale = std::min(viewport->Size.y / kLayoutHeight, viewport->Size.x / (kMenuWidth + 2.0f * kPadSide));
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.043f, 0.02f, 0.114f, 0.75f));
    ImGui::Begin("##versusentry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoInputs);
    const Painter p(ImGui::GetWindowDrawList(), fonts, scale);
    ImDrawList* draw = p.draw();

    const float item = kItemSize * 1.25f + kHintSize * 1.3f + 2.0f * kItemPadY;
    const float height = kPadTop + kTitleSize * 1.15f + kColumnsGap +
                         static_cast<float>(items.size()) * (item + kItemGap) + kFootGap + kControlsSize * 1.5f +
                         kPadBottom;
    const ImVec2 from(viewport->Pos.x + (viewport->Size.x - p.px(kMenuWidth)) * 0.5f,
                      viewport->Pos.y + std::max(0.0f, (viewport->Size.y - p.px(height)) * 0.5f));
    const ImVec2 to(from.x + p.px(kMenuWidth), from.y + p.px(height));
    panel(p, from, to);

    const float left = from.x + p.px(kPadSide);
    const float right = to.x - p.px(kPadSide);
    float y = from.y + p.px(kPadTop);
    p.centred(kTitleSize, left, right + p.px(3.0f), y + p.px(2.0f), kTitleShadow, "VERSUS", true);
    y = p.centred(kTitleSize, left, right, y, kTitle, "VERSUS", true, 1.15f) + p.px(kColumnsGap);

    for (const Item& entry : items) {
        const bool selected = menu.row() == entry.row;
        const bool available = VersusEntryMenu::available(entry.row);
        const ImVec2 box_from(left, y);
        const ImVec2 box_to(right, y + p.px(item));
        if (selected) {
            litRow(p, box_from, box_to);
        }
        const ImU32 color = available ? (selected ? kTitle : kSub) : rgba(0x8a, 0x80, 0xa8);
        float line = p.centred(kItemSize, left, right, y + p.px(kItemPadY), color, entry.label, true);
        p.centred(kHintSize, left, right, line, available ? kNote : rgba(0x8a, 0x80, 0xa8), entry.note);
        y += p.px(item + kItemGap);
    }
    y += p.px(kFootGap - kItemGap);
    const std::string controls = std::string(enter) + ": select   " + std::string(back) + ": back";
    p.centred(kControlsSize, left, right, y, kKey, controls.c_str());

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

}  // namespace tox2
