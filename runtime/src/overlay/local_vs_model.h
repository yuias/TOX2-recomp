// Decision logic of the Local VS character select: what each player has picked, which row their cursor is on,
// and when both are ready. Pure, with no ImGui, pad or game state, so it can be tested on its own. The screen
// (local_vs_screen.h) draws it and the overlay applies the result to the game.

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tox2 {

// Character ids as the game's party list has them: 1 Jude .. 9 Ludger.
inline constexpr std::uint32_t kFirstCharacter = 1;
inline constexpr std::uint32_t kLastCharacter = 9;
inline constexpr std::uint32_t kLudger = 9;
// The levels the runtime knows the EXP for (pvpLevelExp in core/guest_dump.h).
inline constexpr std::array<std::uint32_t, 3> kLocalVsLevels = {30, 50, 100};
// Ludger's weapons, in the order of their arte sets in his record.
enum class LudgerWeapon : std::uint8_t { DualSwords, Hammer, Guns };
inline constexpr std::size_t kLudgerWeaponCount = 3;
// Each player's version of their character. Balanced plays by the Versus rules (ailments halved, the Stun limits, no
// Confusion; Balanced Ludger also has 8 artes per weapon, none with L1). Chaos plays by the game's own ailment rules
// (Ludger keeps all 16 per weapon); the arte changes (use counts, guard break on fast Stun artes, no free AC) apply to
// both. Offline the two players pick freely; the ailment rules are Balanced only while both
// picked Balanced. Online both have to agree on one (not built yet).
enum class CharacterVersion : std::uint8_t { Balanced, Chaos };
inline constexpr std::size_t kCharacterVersionCount = 2;

const char* characterName(std::uint32_t character);
const char* characterVersionName(std::uint32_t character, CharacterVersion version);
// Two short lines that explain a version under its row.
std::array<const char*, 2> characterVersionDescription(std::uint32_t character, CharacterVersion version);

enum class SelectAction : std::uint8_t { Up, Down, Left, Right, Accept, Back };

// The rows of one player's half, top to bottom. Weapon shows when the character has a weapon list (Ludger's is his
// dual swords); Variant is the character's version (Balanced or Chaos).
enum class SelectRow : std::uint8_t { Character, Level, Weapon, Variant, Control, Ready };

// The control modes a player can start the duel in, in the order the row and the game's own Select step through them.
// The values are the game's (0 Auto, 1 Semi-Auto, 2 Manual), so the mode goes into the game unchanged.
enum class ControlMode : std::uint8_t { Auto, SemiAuto, Manual };
inline constexpr std::size_t kControlModeCount = 3;
const char* controlModeName(ControlMode mode);

// One weapon a character can be given: its item number (the low bits of the item id 0x01xxxxxx), its name, and its
// P. ATK and A. ATK from the game's weapon list (0 when the table does not have them).
struct WeaponOption {
    std::uint32_t number = 0;
    std::string name;
    std::uint32_t p_atk = 0;
    std::uint32_t a_atk = 0;

    std::uint32_t strength() const { return p_atk + a_atk; }
};

// The weapons each list may pick, and the one it starts on. The overlay fills it from the weapon table file when the
// screen opens.
struct WeaponChoices {
    std::vector<WeaponOption> options;
    std::size_t default_index = 0;
};
// The weapon lists: one per character id (Ludger's is his dual swords), then Ludger's hammers and his guns.
inline constexpr std::uint32_t kLudgerHammerList = kLastCharacter + 1;
inline constexpr std::uint32_t kLudgerGunsList = kLastCharacter + 2;
using WeaponCatalog = std::array<WeaponChoices, kLudgerGunsList + 1>;
// Milla, Gaius and Muzet join later in the story, so their starting weapons are two to three times as strong as the
// others'. The opponent of one of them starts on their own weapon closest in strength (see LocalVsModel).
inline constexpr std::array<std::uint32_t, 3> kStrongStarters = {2, 7, 8};

struct PlayerPick {
    std::uint32_t character = kFirstCharacter;
    std::size_t level_index = 0;  // into kLocalVsLevels
    CharacterVersion version = CharacterVersion::Balanced;
    std::size_t weapon_index = 0;  // into the character's WeaponChoices::options
    std::size_t hammer_index = 0;  // Ludger: into the kLudgerHammerList options
    std::size_t guns_index = 0;    // Ludger: into the kLudgerGunsList options
    bool weapon_matched = false;   // the weapon was raised to match a strong starter's
    // Semi-Auto is what a new game starts on. Picked here, the mode is part of the match's start, the same for both
    // sides of an online match; the Select double tap can still change it during the duel.
    ControlMode control = ControlMode::SemiAuto;
    SelectRow row = SelectRow::Character;
    bool ready = false;

    std::uint32_t level() const { return kLocalVsLevels[level_index]; }
};

// How long both players stay ready before the picks go through; either can still back out meanwhile.
inline constexpr std::chrono::milliseconds kLocalVsStartDelay{3000};

class LocalVsModel {
public:
    using Clock = std::chrono::steady_clock;

    // P1 starts on Ludger and P2 on Jude, so the two never start on the same character.
    LocalVsModel();

    // Sets the weapons to choose from and puts both players on their character's default weapon.
    void setWeapons(WeaponCatalog catalog);
    // The weapon `player` has picked (Ludger: his dual swords), or nothing (no weapon known for the character).
    const WeaponOption* weapon(int player) const;
    // Ludger's hammer and guns for `player`: matched like the swords, with no row of their own. Nothing when the
    // player is not Ludger or the table has no such list.
    const WeaponOption* ludgerHammer(int player) const;
    const WeaponOption* ludgerGuns(int player) const;

    // Applies one action of `player` (0 or 1). Ignored once the select has started or is cancelled.
    void apply(int player, SelectAction action);

    const PlayerPick& pick(int player) const { return picks_[player == 0 ? 0 : 1]; }
    // Both players are ready: the countdown runs.
    bool bothReady() const { return picks_[0].ready && picks_[1].ready; }
    // Advances the countdown to `now`: it starts when both are ready and resets when either backs out.
    void tick(Clock::time_point now);
    // Both stayed ready for kLocalVsStartDelay: the picks are final.
    bool started() const { return started_; }
    // Whole seconds left on the countdown, rounded up (3, 2, 1); 0 when it is not running.
    int secondsLeft(Clock::time_point now) const;
    // Takes both players' Ready back, for when the picks could not be applied.
    void unready();
    // A player backed out of the screen from the top row before being ready.
    bool cancelled() const { return cancelled_; }
    // Back on the screen after leaving it (the rules page in between): the picks are kept.
    void resume() { cancelled_ = false; }

private:
    bool rowShown(const PlayerPick& pick, SelectRow row) const;
    void moveRow(PlayerPick& pick, int step);
    void change(int player, int step);
    void resetWeapon(PlayerPick& pick) const;
    // Puts each player on their starting weapons, then raises the weapons of the opponent of a strong starter
    // (kStrongStarters) to their own weapon closest in strength to the strongest starting weapon in the match. Runs
    // whenever a character changes, so a weapon picked by hand lasts until either player changes character.
    void matchWeapons();
    const WeaponOption* option(std::uint32_t list, std::size_t index) const;

    std::array<PlayerPick, 2> picks_{};
    WeaponCatalog weapons_{};
    bool cancelled_ = false;
    bool started_ = false;
    std::optional<Clock::time_point> both_ready_since_;
};

// The match rules both players agree on before the character select. The values are the trainer's own match
// settings (core/threads.h); the overlay reads them in when the page opens and writes them back on Continue.
struct LocalVsRuleValues {
    std::uint32_t rounds_to_win = 3;  // 2 best of 3, 3 best of 5
    bool even_stats = false;
    std::uint32_t hp_limit = 0;  // 0 none
    std::uint32_t damage_percent = 100;
    bool infinite_tp = false;
    bool ac_limit = true;  // Balance; false is Chaos
};
inline constexpr std::array<std::uint32_t, 4> kLocalVsHpLimits = {0, 1000, 3000, 5000};
inline constexpr std::array<std::uint32_t, 4> kLocalVsDamagePercents = {50, 100, 150, 200};

enum class RulesRow : std::uint8_t { Rounds, EvenStats, Hp, Damage, Tp, Ac, Continue };
inline constexpr std::size_t kRulesRowCount = 7;
enum class RulesChoice : std::uint8_t { Continue, Back };

class LocalVsRules {
public:
    explicit LocalVsRules(LocalVsRuleValues values = {}) : values_(values) {}
    // Up/Down move between the rows, Left/Right change the value, Accept goes to the next row (on Continue it
    // continues), Back leaves Local VS.
    std::optional<RulesChoice> apply(SelectAction action);
    RulesRow row() const { return row_; }
    const LocalVsRuleValues& values() const { return values_; }

    static const char* label(RulesRow row);
    // The row's value as shown, empty for Continue.
    std::string valueText(RulesRow row) const;
    // One short line under the selected row.
    static const char* note(RulesRow row);
    // Left/Right on `row` (wrapping); nothing on Continue.
    void change(RulesRow row, int step);

private:
    LocalVsRuleValues values_;
    RulesRow row_ = RulesRow::Rounds;
};

// What one pad holds this frame, already reduced to the select's six inputs (d-pad or left stick, Cross, Circle).
// The Versus menu that replaces the title's Download Shop: Local VS, Training, Online (not available yet) and Back.
enum class VersusEntryRow : std::uint8_t { LocalVs, Training, Online, Back };
inline constexpr std::size_t kVersusEntryRowCount = 4;
enum class VersusEntryChoice : std::uint8_t { LocalVs, Training, Back };

class VersusEntryMenu {
public:
    // Up/Down move between the rows that can be picked (Online is skipped); Accept picks the row, Back leaves.
    std::optional<VersusEntryChoice> apply(SelectAction action);
    VersusEntryRow row() const { return row_; }
    static bool available(VersusEntryRow row) { return row != VersusEntryRow::Online; }

private:
    VersusEntryRow row_ = VersusEntryRow::LocalVs;
};

// What the training opponent does: stands still, holds guard, or is played by the game's own battle AI.
enum class TrainingBehaviour : std::uint8_t { Stand, Cpu, RunAway, Human };
inline constexpr std::size_t kTrainingBehaviourCount = 4;
std::string_view trainingBehaviourName(TrainingBehaviour behaviour);

// Who gets HP back during training: the opponent only (it never goes down), both players, or nobody (a KO is a KO
// and the round revive stands the fighter up). Refills happen below half HP.
enum class TrainingRecover : std::uint8_t { Dummy, Both, Off };
inline constexpr std::size_t kTrainingRecoverCount = 3;
std::string_view trainingRecoverName(TrainingRecover recover);

// The training setup page, shown in place of the rules: the opponent's behaviour and HP recovery, then Continue to
// the character select, where player 1 picks both fighters. The Versus rules (damage, TP, ...) are changed during
// the duel in the F2 window. Up/Down move, Left/Right change, Accept moves down a row until Continue, Back leaves.
enum class TrainingRow : std::uint8_t { Behaviour, Recover, Continue };
inline constexpr std::size_t kTrainingRowCount = 3;

struct TrainingValues {
    TrainingBehaviour behaviour = TrainingBehaviour::Stand;
    TrainingRecover recover = TrainingRecover::Dummy;
};

class TrainingSetup {
public:
    explicit TrainingSetup(TrainingValues values = {}) : behaviour_(values.behaviour), recover_(values.recover) {}
    std::optional<RulesChoice> apply(SelectAction action);
    TrainingRow row() const { return row_; }
    TrainingBehaviour behaviour() const { return behaviour_; }
    TrainingValues values() const { return {behaviour_, recover_}; }

    static const char* label(TrainingRow row);
    // The row's value as shown, empty for Continue.
    std::string valueText(TrainingRow row) const;
    // The note line under the rows for the selected row.
    std::string_view note() const;

private:
    TrainingBehaviour behaviour_;
    TrainingRecover recover_;
    TrainingRow row_ = TrainingRow::Behaviour;
};

struct SelectSample {
    bool up = false, down = false, left = false, right = false;
    bool accept = false, back = false;
};

// Turns successive samples of one pad into actions: a press acts once, and a held direction repeats after a delay.
// Everything counts as held at construction, so a button still down when the screen opens acts only after it was
// released and pressed again.
class SelectInput {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kRepeatDelay{400};
    static constexpr std::chrono::milliseconds kRepeatInterval{120};

    std::vector<SelectAction> update(const SelectSample& sample, Clock::time_point now);

private:
    struct Key {
        bool held = true;
        Clock::time_point next_repeat = Clock::time_point::max();
    };
    std::array<Key, 6> keys_{};  // in SelectAction order
};

// The level table's file name, looked up in the working directory like pvp-pad-sites.txt.
inline constexpr const char* kLocalVsLevelsFile = "localvs-levels.txt";

// Record words to write for one character at one level: (offset in the character record, value).
using LevelFields = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

// The Local VS level table, read from localvs-levels.txt next to the game. The values are captured from real
// level-ups in the game, so they are kept out of the source. One line per character and level:
//   <character id> <level> <offset>=<value> ...   (offset and value in hex, '#' starts a comment)
class LevelTable {
public:
    // Malformed lines are skipped and counted in skipped().
    static LevelTable parse(std::string_view text);

    std::optional<LevelFields> find(std::uint32_t character, int level) const;
    std::size_t size() const { return entries_.size(); }
    int skipped() const { return skipped_; }

private:
    struct Entry {
        std::uint32_t character;
        int level;
        LevelFields fields;
    };
    std::vector<Entry> entries_;
    int skipped_ = 0;
};

// The weapon table's file name, next to the game like the level table. tools/localvs/make_weapon_table.py makes it
// from the player's own game files, because the weapon names are game text.
inline constexpr const char* kLocalVsWeaponsFile = "localvs-weapons.txt";
// The Versus build (see saveVersusBuild): written from the first save Local VS loads, then applied before each pick.
// Delete it to make a new one from the loaded save. Game data: keep it local.
inline constexpr const char* kVersusBuildFile = "versus-build.bin";
// A character's weapon in the record: the item id 0x01000000 | item number at +0xf0. The game works out the
// weapon's values from it every frame, so writing it equips the weapon.
inline constexpr std::uint32_t kWeaponSlotOffset = 0xf0;
inline constexpr std::uint32_t kWeaponItemBase = 0x01000000;
// Ludger: each weapon's arte set (ludgerArteSet) starts with that weapon's item id, and +0x6f9c holds a second copy of
// the dual swords in hand; his weapon row picks the swords. The hammer and the guns have stats of their own, so they
// are set to his first ones like everyone's starting weapon. Item numbers from the game's weapon list (DSWORD_000,
// HAMMER_000, GUN_000); kLudgerStartSwords also stands in for a weapon table made before his swords were listed.
inline constexpr std::uint32_t kLudgerSwordsCopy = 0x6f9c;
inline constexpr std::uint32_t kLudgerStartSwords = 0x89;
inline constexpr std::uint32_t kLudgerStartHammer = 0x8c;
inline constexpr std::uint32_t kLudgerStartGuns = 0x88;

// The Local VS weapon table, read from localvs-weapons.txt. One line per weapon, in the game's own order:
//   <item number, hex> <list> <starting weapon: 1/0> [<P. ATK>/<A. ATK>] <name ...>   ('#' starts a comment)
// The list is the character id, or kLudgerHammerList / kLudgerGunsList. Tables without the attack values still
// load; their weapons are then not matched.
// catalog() lists each character's weapons and defaults to the starting weapon (the first one if none is marked).
// Malformed lines are skipped and counted in skipped().
WeaponCatalog parseWeaponTable(std::string_view text, int* skipped = nullptr);

// Ludger's arte sets in his character record: one stored set per weapon, kLudgerArteSetStride apart, each a header
// word then the slot words: 4 for the arte button's directions, 4 for the same with L1 held, then 8 right stick
// shortcut types and 8 shortcut arte ids (4 plain, then 4 with L1 held). The active set, what the weapon in hand
// uses, has the same layout at kActiveArteSet. Found with snapshots; the L1 halves of the shortcuts are inferred.

inline constexpr std::uint32_t kLudgerArteSetFirst = 0x4960;
inline constexpr std::uint32_t kLudgerArteSetStride = 0x68;
inline constexpr std::uint32_t kActiveArteSet = 0x4614;
inline constexpr std::uint32_t kArteSetL1Offset = 0x14;               // arte button with L1: 4 words
inline constexpr std::uint32_t kArteSetL1ShortcutTypesOffset = 0x34;  // right stick with L1: 4 type words
inline constexpr std::uint32_t kArteSetL1ShortcutIdsOffset = 0x54;    // right stick with L1: 4 arte id words
inline constexpr std::uint32_t kArteSetL1Words = 12;                  // the three groups of 4

std::uint32_t ludgerArteSet(LudgerWeapon weapon);

// The record words that empty everything Ludger uses with L1 held, for Balanced Ludger: in each weapon's set and the
// active set.
LevelFields ludgerL1ClearFields();

}  // namespace tox2
