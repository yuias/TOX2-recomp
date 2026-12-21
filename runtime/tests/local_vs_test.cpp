// Self-checking tests for the Local VS character select logic (overlay/local_vs_model.h). No game, pad or ImGui.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "core/combo_scaling.h"
#include "overlay/local_vs_model.h"

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (cond) {                                                       \
            ++g_passed;                                                   \
        } else {                                                          \
            ++g_failed;                                                   \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                 \
    } while (false)

using tox2::LevelTable;
using tox2::LocalVsModel;
using tox2::SelectAction;
using tox2::SelectRow;

void startsOnDifferentCharacters() {
    const LocalVsModel model;
    CHECK(model.pick(0).character == tox2::kLudger);
    CHECK(model.pick(1).character == 1);
    CHECK(!model.bothReady() && !model.started() && !model.cancelled());
}

void characterSkipsTheOtherPlayers() {
    LocalVsModel model;
    // P1 on Ludger (9) going right wraps to 1, which P2 has, so it lands on 2.
    model.apply(0, SelectAction::Right);
    CHECK(model.pick(0).character == 2);
    // P2 on 1 going left wraps to 9, now free.
    model.apply(1, SelectAction::Left);
    CHECK(model.pick(1).character == 9);
    // P2 on 9 going right wraps to 1, then skips 2 (P1's).
    model.apply(1, SelectAction::Right);
    CHECK(model.pick(1).character == 1);
    model.apply(1, SelectAction::Right);
    CHECK(model.pick(1).character == 3);
}

void variantRowForEveryCharacter() {
    LocalVsModel model;
    // P1 is Ludger: Character, Level, Variant, Control, Ready.
    model.apply(0, SelectAction::Down);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Variant);
    // P2 is Jude: Level is followed by Variant too, then Control and Ready.
    model.apply(1, SelectAction::Down);
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Variant);
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Control);
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Ready);
    // The cursor stops at the bottom.
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Ready);
}

void versionCycles() {
    LocalVsModel model;
    CHECK(model.pick(0).version == tox2::CharacterVersion::Balanced);
    model.apply(0, SelectAction::Down);
    model.apply(0, SelectAction::Down);
    model.apply(0, SelectAction::Right);
    CHECK(model.pick(0).version == tox2::CharacterVersion::Chaos);
    model.apply(0, SelectAction::Right);  // wraps
    CHECK(model.pick(0).version == tox2::CharacterVersion::Balanced);
    model.apply(0, SelectAction::Left);
    CHECK(model.pick(0).version == tox2::CharacterVersion::Chaos);
    CHECK(std::string(tox2::characterVersionName(tox2::kLudger, tox2::CharacterVersion::Chaos)) == "Chaos Ludger");
    CHECK(std::string(tox2::characterVersionName(1, tox2::CharacterVersion::Balanced)) == "Balanced");
}

void controlRowCycles() {
    LocalVsModel model;
    // Both start on Semi-Auto, like a new game; Right steps Semi-Auto -> Manual -> Auto as the game's Select does.
    CHECK(model.pick(1).control == tox2::ControlMode::SemiAuto);
    model.apply(1, SelectAction::Down);
    model.apply(1, SelectAction::Down);
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Control);
    model.apply(1, SelectAction::Right);
    CHECK(model.pick(1).control == tox2::ControlMode::Manual);
    model.apply(1, SelectAction::Right);
    CHECK(model.pick(1).control == tox2::ControlMode::Auto);
    model.apply(1, SelectAction::Right);  // wraps
    CHECK(model.pick(1).control == tox2::ControlMode::SemiAuto);
    model.apply(1, SelectAction::Left);
    CHECK(model.pick(1).control == tox2::ControlMode::Auto);
    // The game's values: 0 Auto, 1 Semi-Auto, 2 Manual.
    CHECK(static_cast<int>(tox2::ControlMode::Auto) == 0 && static_cast<int>(tox2::ControlMode::SemiAuto) == 1 &&
          static_cast<int>(tox2::ControlMode::Manual) == 2);
    CHECK(std::string(tox2::controlModeName(tox2::ControlMode::SemiAuto)) == "Semi-Auto");
}

void levelCycles() {
    LocalVsModel model;
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).level() == 30);
    model.apply(1, SelectAction::Right);
    CHECK(model.pick(1).level() == 50);
    model.apply(1, SelectAction::Left);
    model.apply(1, SelectAction::Left);
    CHECK(model.pick(1).level() == 100);
}

void bothReadyConfirms() {
    using Clock = LocalVsModel::Clock;
    using std::chrono::milliseconds;
    LocalVsModel model;
    const Clock::time_point t0{};
    // Accept moves down a row until Ready, where it readies.
    for (int i = 0; i < 5; ++i) model.apply(0, SelectAction::Accept);
    CHECK(model.pick(0).ready);
    CHECK(!model.bothReady());
    // A ready player ignores everything but Back.
    model.apply(0, SelectAction::Left);
    CHECK(model.pick(0).character == tox2::kLudger);
    model.apply(0, SelectAction::Back);
    CHECK(!model.pick(0).ready);
    for (int i = 0; i < 5; ++i) model.apply(0, SelectAction::Accept);
    for (int i = 0; i < 5; ++i) model.apply(1, SelectAction::Accept);
    CHECK(model.bothReady());

    // The countdown: 3, 2, 1, then started.
    model.tick(t0);
    CHECK(!model.started() && model.secondsLeft(t0) == 3);
    model.tick(t0 + milliseconds(1500));
    CHECK(!model.started() && model.secondsLeft(t0 + milliseconds(1500)) == 2);
    model.tick(t0 + milliseconds(2999));
    CHECK(!model.started() && model.secondsLeft(t0 + milliseconds(2999)) == 1);

    // Backing out during the countdown stops it; readying again starts it over.
    model.apply(1, SelectAction::Back);
    model.tick(t0 + milliseconds(3500));
    CHECK(!model.started() && model.secondsLeft(t0 + milliseconds(3500)) == 0);
    model.apply(1, SelectAction::Accept);
    model.tick(t0 + milliseconds(4000));
    CHECK(model.secondsLeft(t0 + milliseconds(4000)) == 3);
    model.tick(t0 + milliseconds(7000));
    CHECK(model.started());

    // After starting, actions change nothing until unready().
    model.apply(1, SelectAction::Back);
    CHECK(model.started() && model.pick(1).ready);
    model.unready();
    CHECK(!model.started() && !model.bothReady() && !model.pick(0).ready && !model.pick(1).ready);
}

void backFromTopRowCancels() {
    LocalVsModel model;
    model.apply(1, SelectAction::Down);
    model.apply(1, SelectAction::Back);  // back to the top row first
    CHECK(model.pick(1).row == SelectRow::Character && !model.cancelled());
    model.apply(1, SelectAction::Back);
    CHECK(model.cancelled());
}

void inputActsOncePerPressAndRepeats() {
    using Clock = tox2::SelectInput::Clock;
    tox2::SelectInput input;
    const Clock::time_point t0{};
    tox2::SelectSample held;
    held.right = true;
    held.accept = true;
    // Held when the screen opened: nothing until released.
    CHECK(input.update(held, t0).empty());
    CHECK(input.update({}, t0).empty());
    std::vector<SelectAction> actions = input.update(held, t0);
    CHECK(actions.size() == 2);
    // Accept never repeats; Right repeats after the delay, then at the interval.
    CHECK(input.update(held, t0 + std::chrono::milliseconds(100)).empty());
    actions = input.update(held, t0 + tox2::SelectInput::kRepeatDelay);
    CHECK(actions.size() == 1 && actions[0] == SelectAction::Right);
    CHECK(input.update(held, t0 + tox2::SelectInput::kRepeatDelay + std::chrono::milliseconds(10)).empty());
    actions = input.update(held, t0 + tox2::SelectInput::kRepeatDelay + tox2::SelectInput::kRepeatInterval);
    CHECK(actions.size() == 1);
}

void levelTableParses() {
    const LevelTable table = LevelTable::parse(
            "# comment line\n"
            "9 30 c=1e 24=6ee\r\n"
            "1 50 c=32  # trailing comment\n"
            "\n"
            "10 30 c=1e\n"      // character out of range
            "9 30 c=1e 25=1\n"  // offset not a multiple of 4
            "9 x c=1\n"         // level not a number
            "9 50 c=zz\n"       // value not hex
            "1 50 c=33\n");     // replaces the earlier Jude 50 line
    CHECK(table.size() == 3);
    CHECK(table.skipped() == 4);
    const auto ludger = table.find(9, 30);
    const bool ludger_ok = ludger && ludger->size() == 2 && (*ludger)[0].first == 0x0cu &&
                           (*ludger)[0].second == 0x1eu && (*ludger)[1].first == 0x24u && (*ludger)[1].second == 0x6eeu;
    CHECK(ludger_ok);
    const auto jude = table.find(1, 50);
    CHECK(jude && jude->size() == 1 && (*jude)[0].second == 0x33);
    CHECK(!table.find(9, 100));
    CHECK(LevelTable::parse("").size() == 0);
}

void ludgerL1Cleared() {
    using tox2::LudgerWeapon;
    CHECK(tox2::ludgerArteSet(LudgerWeapon::DualSwords) == 0x4960u);
    CHECK(tox2::ludgerArteSet(LudgerWeapon::Hammer) == 0x49c8u);
    CHECK(tox2::ludgerArteSet(LudgerWeapon::Guns) == 0x4a30u);
    const auto fields = tox2::ludgerL1ClearFields();
    // Three weapon sets and the active set, 12 L1 words each, all set to 0.
    CHECK(fields.size() == 4u * tox2::kArteSetL1Words);
    CHECK(fields[0].first == 0x4974u);   // Dual Swords: arte button with L1, neutral (set + 0x14)
    CHECK(fields[4].first == 0x4994u);   // Dual Swords: right stick with L1, first type (set + 0x34)
    CHECK(fields[8].first == 0x49b4u);   // Dual Swords: right stick with L1, first arte id (set + 0x54)
    CHECK(fields[12].first == 0x49dcu);  // Hammer
    CHECK(fields[24].first == 0x4a44u);  // Guns
    CHECK(fields[36].first == 0x4628u);  // active set: where the L1 test arte landed
    const bool all_zero =
            std::all_of(fields.begin(), fields.end(), [](const auto& field) { return field.second == 0u; });
    CHECK(all_zero);
    // Never touches the arte button (set + 0x04..0x10) or the plain right stick (types 0x24..0x30, ids 0x44..0x50).
    const bool keeps_plain = std::none_of(fields.begin(), fields.end(), [](const auto& field) {
        const std::uint32_t at = field.first >= 0x4960u ? (field.first - 0x4960u) % 0x68u : field.first - 0x4614u;
        return at < 0x14u || (at >= 0x24u && at < 0x34u) || (at >= 0x44u && at < 0x54u);
    });
    CHECK(keeps_plain);
}

}  // namespace

void versusEntrySkipsOnline() {
    tox2::VersusEntryMenu menu;
    CHECK(menu.row() == tox2::VersusEntryRow::LocalVs);
    CHECK(!menu.apply(tox2::SelectAction::Down));
    CHECK(menu.row() == tox2::VersusEntryRow::Training);
    CHECK(!menu.apply(tox2::SelectAction::Down));
    CHECK(menu.row() == tox2::VersusEntryRow::Back);  // Online is not available
    CHECK(!menu.apply(tox2::SelectAction::Down));
    CHECK(menu.row() == tox2::VersusEntryRow::LocalVs);  // wraps
    CHECK(!menu.apply(tox2::SelectAction::Up));
    CHECK(menu.row() == tox2::VersusEntryRow::Back);
}

void versusEntryChoices() {
    tox2::VersusEntryMenu menu;
    CHECK(menu.apply(tox2::SelectAction::Accept) == tox2::VersusEntryChoice::LocalVs);
    CHECK(menu.apply(tox2::SelectAction::Back) == tox2::VersusEntryChoice::Back);
    menu.apply(tox2::SelectAction::Down);
    CHECK(menu.apply(tox2::SelectAction::Accept) == tox2::VersusEntryChoice::Training);
    menu.apply(tox2::SelectAction::Down);
    CHECK(menu.apply(tox2::SelectAction::Accept) == tox2::VersusEntryChoice::Back);
    CHECK(!menu.apply(tox2::SelectAction::Left));
}

void weaponTableParses() {
    int skipped = -1;
    const tox2::WeaponCatalog catalog = tox2::parseWeaponTable(
            "# comment\n1 1 1 Knuckle A\n3 1 0 Knuckle B\r\n18 2 0 Sword A\n139 2 1 Sword B\n"
            "zz 1 0 Bad\n5 12 0 Bad\n7 1 2 Bad\n8 1 0\n",
            &skipped);
    CHECK(skipped == 4);
    CHECK(catalog[1].options.size() == 2 && catalog[1].default_index == 0);
    CHECK(catalog[1].options[1].number == 3 && catalog[1].options[1].name == "Knuckle B");
    CHECK(catalog[2].options.size() == 2 && catalog[2].default_index == 1);
    CHECK(catalog[2].options[1].number == 0x139 && catalog[2].options[1].name == "Sword B");
    CHECK(catalog[9].options.empty());
}

void weaponRowFollowsTheCharacter() {
    tox2::WeaponCatalog catalog{};
    catalog[1].options = {{1, "Knuckle A"}, {3, "Knuckle B"}};
    catalog[2].options = {{0x18, "Sword A"}, {0x19, "Sword C"}, {0x1a, "Sword D"}};
    catalog[2].default_index = 1;
    LocalVsModel model;
    model.setWeapons(catalog);
    CHECK(model.weapon(0) == nullptr);  // P1 starts on Ludger, who has no swords in this catalog: no weapon row
    CHECK(model.weapon(1) != nullptr && model.weapon(1)->number == 1);
    // P2: Down, Down reaches Weapon (Character -> Level -> Weapon); right changes it.
    model.apply(1, SelectAction::Down);
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Weapon);
    model.apply(1, SelectAction::Right);
    CHECK(model.weapon(1)->number == 3);
    model.apply(1, SelectAction::Right);
    CHECK(model.weapon(1)->number == 1);  // wraps
    // Another character starts on its own default weapon.
    model.apply(1, SelectAction::Back);
    model.apply(1, SelectAction::Right);
    CHECK(model.pick(1).character == 2);
    CHECK(model.weapon(1)->number == 0x19);
    // Ludger without swords in the catalog has no weapon row: the cursor goes from Version to Ready.
    model.apply(0, SelectAction::Down);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Variant);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Control);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Ready);
}

void ludgerWeaponRowPicksHisSwords() {
    tox2::WeaponCatalog catalog{};
    catalog[1].options = {{1, "Knuckle A"}};
    catalog[tox2::kLudger].options = {{0x89, "Swords A"}, {0x8a, "Swords B"}};
    LocalVsModel model;
    model.setWeapons(catalog);
    // Ludger starts on his default swords; his rows are Character, Level, Weapon, Version, Control, Ready.
    CHECK(model.weapon(0) != nullptr && model.weapon(0)->number == 0x89);
    model.apply(0, SelectAction::Down);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Weapon);
    model.apply(0, SelectAction::Right);
    CHECK(model.weapon(0)->number == 0x8a);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Variant);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Control);
    model.apply(0, SelectAction::Down);
    CHECK(model.pick(0).row == SelectRow::Ready);
}

void weaponTableReadsAttackValues() {
    int skipped = -1;
    const tox2::WeaponCatalog catalog = tox2::parseWeaponTable(
            "1 1 1 97/97 Knuckle A\n8c 10 1 176/162 Hammer A\n88 11 1 Guns A\n5 12 0 Bad\n", &skipped);
    CHECK(skipped == 1);
    CHECK(catalog[1].options[0].p_atk == 97 && catalog[1].options[0].name == "Knuckle A");
    CHECK(catalog[tox2::kLudgerHammerList].options[0].strength() == 338);
    CHECK(catalog[tox2::kLudgerGunsList].options[0].strength() == 0 &&
          catalog[tox2::kLudgerGunsList].options[0].name == "Guns A");
}

void strongStarterRaisesTheOpponent() {
    tox2::WeaponCatalog catalog{};
    catalog[1].options = {{1, "Knuckle A", 97, 97}, {2, "Knuckle B", 300, 300}, {3, "Knuckle C", 440, 440}};
    catalog[7].options = {{0x86, "Gaius sword", 447, 420}};
    catalog[tox2::kLudger].options = {{0x89, "Swords A", 97, 97}, {0x8a, "Swords B", 430, 430}};
    catalog[tox2::kLudgerHammerList].options = {{0x8c, "Hammer A", 176, 162}, {0xbe, "Hammer B", 450, 420}};
    catalog[tox2::kLudgerGunsList].options = {{0x88, "Guns A", 167, 172}};
    LocalVsModel model;
    model.setWeapons(catalog);
    // Ludger against Jude: nobody is a strong starter, both keep their starting weapons.
    CHECK(model.weapon(0)->number == 0x89 && model.ludgerHammer(0)->number == 0x8c);
    CHECK(model.weapon(1)->number == 1 && !model.pick(1).weapon_matched);
    // Jude picks a weapon himself, then P1 goes to Gaius (Ludger -> Jude taken -> Milla ... ): step left from 9 to 8,
    // 7 is Gaius.
    model.apply(0, SelectAction::Left);
    model.apply(0, SelectAction::Left);
    CHECK(model.pick(0).character == 7);
    // Jude is raised to the knuckles closest to 867.
    CHECK(model.weapon(1)->number == 3 && model.pick(1).weapon_matched);
    // A weapon picked by hand lasts until a character changes; then the weapons are matched again.
    model.apply(1, SelectAction::Down);
    model.apply(1, SelectAction::Down);
    CHECK(model.pick(1).row == SelectRow::Weapon);
    model.apply(1, SelectAction::Left);
    CHECK(model.weapon(1)->number == 2 && !model.pick(1).weapon_matched);
    model.apply(0, SelectAction::Left);  // Gaius -> Leia: no strong starter left
    CHECK(model.weapon(1)->number == 1);
    // P2 goes to Ludger against Gaius: swords and hammer raised, guns have nothing stronger.
    model.apply(0, SelectAction::Right);  // back to Gaius
    model.apply(1, SelectAction::Back);
    model.apply(1, SelectAction::Left);  // Jude -> Ludger (wraps)
    CHECK(model.pick(1).character == tox2::kLudger);
    CHECK(model.weapon(1)->number == 0x8a && model.ludgerHammer(1)->number == 0xbe);
    CHECK(model.ludgerGuns(1)->number == 0x88);
}

void rulesRowsChangeAndContinue() {
    using tox2::LocalVsRules;
    using tox2::RulesChoice;
    using tox2::RulesRow;
    LocalVsRules rules;
    CHECK(rules.values().rounds_to_win == 3);
    rules.apply(SelectAction::Right);
    CHECK(rules.values().rounds_to_win == 2);
    CHECK(rules.valueText(RulesRow::Rounds) == "Best of 3");
    // Accept moves down a row until Continue, where it continues.
    rules.apply(SelectAction::Accept);
    CHECK(rules.row() == RulesRow::EvenStats);
    rules.apply(SelectAction::Down);
    rules.apply(SelectAction::Left);  // HP wraps from Full to the highest cap
    CHECK(rules.values().hp_limit == 5000);
    rules.apply(SelectAction::Down);
    rules.apply(SelectAction::Right);
    CHECK(rules.values().damage_percent == 150);
    rules.apply(SelectAction::Up);
    rules.apply(SelectAction::Up);
    rules.apply(SelectAction::Up);
    CHECK(rules.row() == RulesRow::Rounds);
    rules.apply(SelectAction::Up);  // wraps to Continue
    CHECK(rules.row() == RulesRow::Continue);
    CHECK(rules.apply(SelectAction::Accept) == RulesChoice::Continue);
    CHECK(rules.apply(SelectAction::Back) == RulesChoice::Back);
}

void backFromTopRowResumes() {
    tox2::LocalVsModel model;
    model.apply(0, SelectAction::Right);
    const std::uint32_t picked = model.pick(0).character;
    model.apply(0, SelectAction::Back);
    CHECK(model.cancelled());
    model.resume();
    CHECK(!model.cancelled());
    CHECK(model.pick(0).character == picked);
}

void trainingSetupRows() {
    using tox2::RulesChoice;
    using tox2::TrainingBehaviour;
    using tox2::TrainingRecover;
    using tox2::TrainingRow;
    tox2::TrainingSetup setup;
    CHECK(setup.behaviour() == TrainingBehaviour::Stand);
    setup.apply(SelectAction::Right);
    CHECK(setup.behaviour() == TrainingBehaviour::Cpu);
    setup.apply(SelectAction::Left);
    setup.apply(SelectAction::Left);  // wraps from Stand to Player 2
    CHECK(setup.behaviour() == TrainingBehaviour::Human);
    CHECK(setup.valueText(TrainingRow::Behaviour) == "Player 2");
    setup.apply(SelectAction::Left);
    CHECK(setup.behaviour() == TrainingBehaviour::RunAway);
    CHECK(setup.valueText(TrainingRow::Behaviour) == "Run away (WIP)");
    CHECK(!setup.apply(SelectAction::Accept));  // moves down to Recover HP
    CHECK(setup.row() == TrainingRow::Recover);
    setup.apply(SelectAction::Right);
    CHECK(setup.values().recover == TrainingRecover::Both);
    CHECK(std::string(tox2::TrainingSetup::label(TrainingRow::Recover)) == "Recover HP");
    setup.apply(SelectAction::Up);
    setup.apply(SelectAction::Up);  // wraps to Continue
    CHECK(setup.row() == TrainingRow::Continue);
    setup.apply(SelectAction::Right);  // nothing to change on Continue
    CHECK(setup.valueText(TrainingRow::Continue).empty());
    CHECK(setup.apply(SelectAction::Accept) == RulesChoice::Continue);
    CHECK(setup.apply(SelectAction::Back) == RulesChoice::Back);
}

void comboScalingFollowsTheDraft() {
    CHECK(tox2::comboDamagePercent(0) == 100u);
    CHECK(tox2::comboDamagePercent(1) == 100u);
    CHECK(tox2::comboDamagePercent(2) == 94u);
    CHECK(tox2::comboDamagePercent(10) == 46u);
    CHECK(tox2::comboDamagePercent(15) == 16u);
    CHECK(tox2::comboDamagePercent(16) == 15u);
    CHECK(tox2::comboDamagePercent(99) == 15u);
    CHECK(tox2::scaledHpAfterHit(1000, 900, 50) == 950u);
    CHECK(tox2::scaledHpAfterHit(1000, 900, 100) == 900u);
    CHECK(tox2::scaledHpAfterHit(1000, 999, 15) == 999u);   // at least 1 HP per hit
    CHECK(tox2::scaledHpAfterHit(1000, 0, 15) == 0u);       // the game's KO stands
    CHECK(tox2::scaledHpAfterHit(900, 1000, 15) == 1000u);  // a heal is not touched
    CHECK(tox2::comboTpPermille(1) == 30u);
    CHECK(tox2::comboTpPermille(2) == 25u);
    CHECK(tox2::comboTpPermille(6) == 5u);
    CHECK(tox2::comboTpPermille(40) == 5u);
}

int main() {
    comboScalingFollowsTheDraft();
    startsOnDifferentCharacters();
    characterSkipsTheOtherPlayers();
    variantRowForEveryCharacter();
    ludgerWeaponRowPicksHisSwords();
    weaponTableReadsAttackValues();
    strongStarterRaisesTheOpponent();
    versionCycles();
    controlRowCycles();
    levelCycles();
    versusEntrySkipsOnline();
    versusEntryChoices();
    bothReadyConfirms();
    backFromTopRowCancels();
    inputActsOncePerPressAndRepeats();
    levelTableParses();
    ludgerL1Cleared();
    weaponTableParses();
    weaponRowFollowsTheCharacter();
    rulesRowsChangeAndContinue();
    backFromTopRowResumes();
    trainingSetupRows();
    std::printf("local vs tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
