#include "overlay/local_vs_model.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <system_error>
#include <utility>

namespace tox2 {

const char* characterName(std::uint32_t character) {
    static constexpr std::array<const char*, 10> kNames = {"?",     "Jude", "Milla", "Alvin", "Elize",
                                                           "Rowen", "Leia", "Gaius", "Muzet", "Ludger"};
    return character < kNames.size() ? kNames[character] : "?";
}

const char* controlModeName(ControlMode mode) {
    switch (mode) {
        case ControlMode::Auto: return "Auto";
        case ControlMode::SemiAuto: return "Semi-Auto";
        case ControlMode::Manual: return "Manual";
    }
    return "";
}

const char* characterVersionName(std::uint32_t character, CharacterVersion version) {
    const bool ludger = character == kLudger;
    switch (version) {
        case CharacterVersion::Balanced: return ludger ? "Balanced Ludger" : "Balanced";
        case CharacterVersion::Chaos: return ludger ? "Chaos Ludger" : "Chaos";
    }
    return "?";
}

std::array<const char*, 2> characterVersionDescription(std::uint32_t character, CharacterVersion version) {
    if (character == kLudger) {
        switch (version) {
            case CharacterVersion::Balanced: return {"Versus rules. 24 artes: 3 weapons x 8,", "none with L1."};
            case CharacterVersion::Chaos:
                return {"Game's ailment rules. 48 artes, L1 too;", "artes still follow the Balanced rules."};
        }
    }
    switch (version) {
        case CharacterVersion::Balanced:
            return {"Versus rules: ailments last half as long,", "Stun limits, no Confusion."};
        case CharacterVersion::Chaos:
            return {"The game's own ailment rules (full length);", "artes still follow the Balanced rules."};
    }
    return {"", ""};
}

LocalVsModel::LocalVsModel() {
    picks_[0].character = kLudger;
    picks_[1].character = kFirstCharacter;
}

void LocalVsModel::setWeapons(WeaponCatalog catalog) {
    weapons_ = std::move(catalog);
    for (PlayerPick& pick : picks_) resetWeapon(pick);
    matchWeapons();
}

void LocalVsModel::resetWeapon(PlayerPick& pick) const {
    const auto start = [&](std::uint32_t list) {
        const WeaponChoices& choices = weapons_[list];
        return choices.default_index < choices.options.size() ? choices.default_index : 0;
    };
    pick.weapon_index = start(pick.character);
    pick.hammer_index = start(kLudgerHammerList);
    pick.guns_index = start(kLudgerGunsList);
    pick.weapon_matched = false;
}

void LocalVsModel::matchWeapons() {
    const auto starting_strength = [&](std::uint32_t list) -> std::uint32_t {
        const WeaponChoices& choices = weapons_[list];
        return choices.default_index < choices.options.size() ? choices.options[choices.default_index].strength() : 0;
    };
    std::uint32_t target = 0;
    for (const PlayerPick& pick : picks_) {
        for (const std::uint32_t strong : kStrongStarters) {
            if (pick.character == strong) target = std::max(target, starting_strength(pick.character));
        }
    }
    // The weapon of `list` closest in strength to the target, when the starting weapon is more than 10% weaker.
    const auto matched = [&](std::uint32_t list, std::size_t start) {
        const WeaponChoices& choices = weapons_[list];
        const std::uint32_t own = starting_strength(list);
        if (target == 0 || own == 0 || own * 10 >= target * 9) return start;
        std::size_t best = start;
        std::uint32_t best_gap = target - own;
        for (std::size_t i = 0; i < choices.options.size(); ++i) {
            const std::uint32_t strength = choices.options[i].strength();
            if (strength == 0) continue;
            const std::uint32_t gap = strength > target ? strength - target : target - strength;
            if (gap < best_gap) {
                best = i;
                best_gap = gap;
            }
        }
        return best;
    };
    for (PlayerPick& pick : picks_) {
        resetWeapon(pick);
        const std::size_t start = pick.weapon_index;
        pick.weapon_index = matched(pick.character, start);
        pick.weapon_matched = pick.weapon_index != start;
        if (pick.character == kLudger) {
            pick.hammer_index = matched(kLudgerHammerList, pick.hammer_index);
            pick.guns_index = matched(kLudgerGunsList, pick.guns_index);
        }
    }
}

const WeaponOption* LocalVsModel::option(std::uint32_t list, std::size_t index) const {
    const WeaponChoices& choices = weapons_[list];
    return index < choices.options.size() ? &choices.options[index] : nullptr;
}

const WeaponOption* LocalVsModel::weapon(int player) const {
    const PlayerPick& p = pick(player);
    return option(p.character, p.weapon_index);
}

const WeaponOption* LocalVsModel::ludgerHammer(int player) const {
    const PlayerPick& p = pick(player);
    return p.character == kLudger ? option(kLudgerHammerList, p.hammer_index) : nullptr;
}

const WeaponOption* LocalVsModel::ludgerGuns(int player) const {
    const PlayerPick& p = pick(player);
    return p.character == kLudger ? option(kLudgerGunsList, p.guns_index) : nullptr;
}

bool LocalVsModel::rowShown(const PlayerPick& pick, SelectRow row) const {
    if (row == SelectRow::Weapon) return !weapons_[pick.character].options.empty();
    return true;
}

void LocalVsModel::moveRow(PlayerPick& pick, int step) {
    int row = static_cast<int>(pick.row);
    constexpr int kLast = static_cast<int>(SelectRow::Ready);
    do {
        row += step;
        if (row < 0 || row > kLast) return;  // the cursor stops at the ends
    } while (!rowShown(pick, static_cast<SelectRow>(row)));
    pick.row = static_cast<SelectRow>(row);
}

void LocalVsModel::change(int player, int step) {
    PlayerPick& pick = picks_[player];
    switch (pick.row) {
        case SelectRow::Character: {
            // The party holds each character once, so the other player's character is skipped.
            const std::uint32_t taken = picks_[1 - player].character;
            constexpr auto kCount = static_cast<int>(kLastCharacter - kFirstCharacter + 1);
            int index = static_cast<int>(pick.character - kFirstCharacter);
            do {
                index = (index + step + kCount) % kCount;
            } while (static_cast<std::uint32_t>(index) + kFirstCharacter == taken);
            pick.character = static_cast<std::uint32_t>(index) + kFirstCharacter;
            resetWeapon(pick);
            matchWeapons();
            break;
        }
        case SelectRow::Level: {
            const auto count = static_cast<int>(kLocalVsLevels.size());
            pick.level_index = static_cast<std::size_t>((static_cast<int>(pick.level_index) + step + count) % count);
            break;
        }
        case SelectRow::Variant: {
            const auto count = static_cast<int>(kCharacterVersionCount);
            pick.version = static_cast<CharacterVersion>((static_cast<int>(pick.version) + step + count) % count);
            break;
        }
        case SelectRow::Control: {
            // Right goes Semi-Auto -> Manual -> Auto, the way the game's Select does.
            const auto count = static_cast<int>(kControlModeCount);
            pick.control = static_cast<ControlMode>((static_cast<int>(pick.control) + step + count) % count);
            break;
        }
        case SelectRow::Weapon: {
            const auto count = static_cast<int>(weapons_[pick.character].options.size());
            if (count == 0) break;
            pick.weapon_index = static_cast<std::size_t>((static_cast<int>(pick.weapon_index) + step + count) % count);
            pick.weapon_matched = false;
            break;
        }
        case SelectRow::Ready: break;
    }
}

void LocalVsModel::apply(int player, SelectAction action) {
    if (started_ || cancelled_) return;
    player = player == 0 ? 0 : 1;
    PlayerPick& pick = picks_[player];
    if (pick.ready) {
        // A ready player can only take it back.
        if (action == SelectAction::Back) pick.ready = false;
        return;
    }
    switch (action) {
        case SelectAction::Up: moveRow(pick, -1); break;
        case SelectAction::Down: moveRow(pick, 1); break;
        case SelectAction::Left: change(player, -1); break;
        case SelectAction::Right: change(player, 1); break;
        case SelectAction::Accept:
            if (pick.row == SelectRow::Ready) {
                pick.ready = true;
            } else {
                moveRow(pick, 1);
            }
            break;
        case SelectAction::Back:
            if (pick.row == SelectRow::Character) {
                cancelled_ = true;
            } else {
                pick.row = SelectRow::Character;
            }
            break;
    }
    // A row that a character change hid (Ludger's version, the weapon) sends a cursor still on it down to Ready.
    if (!rowShown(pick, pick.row)) pick.row = SelectRow::Ready;
}

void LocalVsModel::tick(Clock::time_point now) {
    if (started_) return;
    if (!bothReady()) {
        both_ready_since_.reset();
        return;
    }
    if (!both_ready_since_) both_ready_since_ = now;
    if (now - *both_ready_since_ >= kLocalVsStartDelay) started_ = true;
}

int LocalVsModel::secondsLeft(Clock::time_point now) const {
    if (started_ || !both_ready_since_ || !bothReady()) return 0;
    const auto left = kLocalVsStartDelay - (now - *both_ready_since_);
    if (left <= Clock::duration::zero()) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
    return static_cast<int>((ms + 999) / 1000);
}

void LocalVsModel::unready() {
    picks_[0].ready = picks_[1].ready = false;
    started_ = false;
    both_ready_since_.reset();
}

std::vector<SelectAction> SelectInput::update(const SelectSample& sample, Clock::time_point now) {
    const std::array<bool, 6> pressed = {sample.up, sample.down, sample.left, sample.right, sample.accept, sample.back};
    std::vector<SelectAction> actions;
    for (std::size_t i = 0; i < keys_.size(); ++i) {
        Key& key = keys_[i];
        const auto action = static_cast<SelectAction>(i);
        const bool repeats = action != SelectAction::Accept && action != SelectAction::Back;
        if (!pressed[i]) {
            key.held = false;
            key.next_repeat = Clock::time_point::max();
            continue;
        }
        if (!key.held) {
            key.held = true;
            key.next_repeat = repeats ? now + kRepeatDelay : Clock::time_point::max();
            actions.push_back(action);
        } else if (now >= key.next_repeat) {
            key.next_repeat = now + kRepeatInterval;
            actions.push_back(action);
        }
    }
    return actions;
}

namespace {

// Parses a hex number without prefix or sign; false on anything else, including overflow past 32 bits.
bool parseHex(std::string_view text, std::uint32_t& out) {
    if (text.empty() || text.size() > 8) return false;
    std::uint32_t value = 0;
    for (const char c : text) {
        int digit = 0;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return false;
        }
        value = value * 16u + static_cast<std::uint32_t>(digit);
    }
    out = value;
    return true;
}

bool parseDecimal(std::string_view text, std::uint32_t& out) {
    if (text.empty() || text.size() > 9) return false;
    std::uint32_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10u + static_cast<std::uint32_t>(c - '0');
    }
    out = value;
    return true;
}

std::vector<std::string_view> splitWords(std::string_view line) {
    std::vector<std::string_view> words;
    std::size_t at = 0;
    while (at < line.size()) {
        while (at < line.size() && (line[at] == ' ' || line[at] == '\t' || line[at] == '\r')) ++at;
        std::size_t end = at;
        while (end < line.size() && line[end] != ' ' && line[end] != '\t' && line[end] != '\r') ++end;
        if (end > at) words.push_back(line.substr(at, end - at));
        at = end;
    }
    return words;
}

}  // namespace

LevelTable LevelTable::parse(std::string_view text) {
    LevelTable table;
    while (!text.empty()) {
        const std::size_t newline = text.find('\n');
        std::string_view line = text.substr(0, newline);
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        const std::vector<std::string_view> words = splitWords(line);
        if (words.empty()) continue;
        std::uint32_t character = 0;
        std::uint32_t level = 0;
        bool ok = words.size() >= 3 && parseDecimal(words[0], character) && parseDecimal(words[1], level) &&
                  character >= kFirstCharacter && character <= kLastCharacter && level >= 1u && level <= 200u;
        LevelFields fields;
        for (std::size_t i = 2; ok && i < words.size(); ++i) {
            const std::size_t equals = words[i].find('=');
            std::uint32_t offset = 0;
            std::uint32_t value = 0;
            ok = equals != std::string_view::npos && parseHex(words[i].substr(0, equals), offset) &&
                 parseHex(words[i].substr(equals + 1), value) && offset % 4u == 0u;
            if (ok) fields.emplace_back(offset, value);
        }
        if (!ok) {
            ++table.skipped_;
            continue;
        }
        table.entries_.push_back(Entry{character, static_cast<int>(level), std::move(fields)});
    }
    return table;
}

std::optional<LevelFields> LevelTable::find(std::uint32_t character, int level) const {
    // A later line for the same character and level replaces an earlier one.
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
        if (it->character == character && it->level == level) return it->fields;
    }
    return std::nullopt;
}

std::uint32_t ludgerArteSet(LudgerWeapon weapon) {
    return kLudgerArteSetFirst + static_cast<std::uint32_t>(weapon) * kLudgerArteSetStride;
}

LevelFields ludgerL1ClearFields() {
    LevelFields fields;
    const auto clear = [&fields](std::uint32_t set) {
        for (const std::uint32_t group :
             {kArteSetL1Offset, kArteSetL1ShortcutTypesOffset, kArteSetL1ShortcutIdsOffset}) {
            for (std::uint32_t i = 0; i < 4u; ++i) fields.emplace_back(set + group + i * 4u, 0u);
        }
    };
    for (std::size_t i = 0; i < kLudgerWeaponCount; ++i) clear(ludgerArteSet(static_cast<LudgerWeapon>(i)));
    clear(kActiveArteSet);
    return fields;
}

std::string_view trainingBehaviourName(TrainingBehaviour behaviour) {
    switch (behaviour) {
        case TrainingBehaviour::Stand: return "Dummy";
        case TrainingBehaviour::Cpu: return "CPU";
        case TrainingBehaviour::RunAway: return "Run away (WIP)";
        case TrainingBehaviour::Human: return "Player 2";
    }
    return "Dummy";
}

std::string_view trainingRecoverName(TrainingRecover recover) {
    switch (recover) {
        case TrainingRecover::Dummy: return "Opponent";
        case TrainingRecover::Both: return "Both";
        case TrainingRecover::Off: return "Off";
    }
    return "Opponent";
}

std::optional<RulesChoice> TrainingSetup::apply(SelectAction action) {
    const auto move = [this](int delta) {
        const int count = static_cast<int>(kTrainingRowCount);
        row_ = static_cast<TrainingRow>((static_cast<int>(row_) + delta + count) % count);
    };
    const auto change = [this](int delta) {
        const auto cycle = [delta](auto value, std::size_t count) {
            const int n = static_cast<int>(count);
            return static_cast<decltype(value)>((static_cast<int>(value) + delta + n) % n);
        };
        if (row_ == TrainingRow::Behaviour) {
            behaviour_ = cycle(behaviour_, kTrainingBehaviourCount);
        } else if (row_ == TrainingRow::Recover) {
            recover_ = cycle(recover_, kTrainingRecoverCount);
        }
    };
    switch (action) {
        case SelectAction::Up: move(-1); break;
        case SelectAction::Down: move(1); break;
        case SelectAction::Left: change(-1); break;
        case SelectAction::Right: change(1); break;
        case SelectAction::Accept:
            if (row_ == TrainingRow::Continue) return RulesChoice::Continue;
            move(1);
            break;
        case SelectAction::Back: return RulesChoice::Back;
    }
    return std::nullopt;
}

const char* TrainingSetup::label(TrainingRow row) {
    switch (row) {
        case TrainingRow::Behaviour: return "Opponent";
        case TrainingRow::Recover: return "Recover HP";
        case TrainingRow::Continue: return "Continue";
    }
    return "";
}

std::string TrainingSetup::valueText(TrainingRow row) const {
    switch (row) {
        case TrainingRow::Behaviour: return std::string(trainingBehaviourName(behaviour_));
        case TrainingRow::Recover: return std::string(trainingRecoverName(recover_));
        case TrainingRow::Continue: return {};
    }
    return {};
}

std::string_view TrainingSetup::note() const {
    switch (row_) {
        case TrainingRow::Behaviour:
            switch (behaviour_) {
                case TrainingBehaviour::Stand:
                    return "A dummy: set its stance, guard and air tech on the training page (hold Select).";
                case TrainingBehaviour::Cpu: return "The game's battle AI plays the opponent.";
                case TrainingBehaviour::RunAway:
                    return "The game's battle AI plays the opponent and keeps its distance once its HP is below 75%.";
                case TrainingBehaviour::Human: return "Player 2 plays the opponent with the second controller.";
            }
            return "";
        case TrainingRow::Recover:
            switch (recover_) {
                case TrainingRecover::Dummy: return "The opponent fills up below half HP and never goes down.";
                case TrainingRecover::Both: return "Both fill up below half HP: nobody goes down.";
                case TrainingRecover::Off: return "A KO is a KO; the fighter stands up again after 3 seconds.";
            }
            return "";
        case TrainingRow::Continue: return "Next: pick both fighters. F2 in the duel: damage, TP and the other rules.";
    }
    return "";
}

std::optional<VersusEntryChoice> VersusEntryMenu::apply(SelectAction action) {
    const auto step = [this](int delta) {
        auto index = static_cast<int>(row_);
        do {
            index = (index + delta + static_cast<int>(kVersusEntryRowCount)) % static_cast<int>(kVersusEntryRowCount);
        } while (!available(static_cast<VersusEntryRow>(index)));
        row_ = static_cast<VersusEntryRow>(index);
    };
    switch (action) {
        case SelectAction::Up: step(-1); break;
        case SelectAction::Down: step(1); break;
        case SelectAction::Accept:
            switch (row_) {
                case VersusEntryRow::LocalVs: return VersusEntryChoice::LocalVs;
                case VersusEntryRow::Training: return VersusEntryChoice::Training;
                default: return VersusEntryChoice::Back;
            }
        case SelectAction::Back: return VersusEntryChoice::Back;
        default: break;
    }
    return std::nullopt;
}

namespace {
// The next entry of `options` after `value` in direction `step`, wrapping; the first entry when `value` is not one.
template <std::size_t N>
std::uint32_t stepOption(const std::array<std::uint32_t, N>& options, std::uint32_t value, int step) {
    std::size_t index = 0;
    for (std::size_t i = 0; i < N; ++i) {
        if (options[i] == value) index = i;
    }
    return options[static_cast<std::size_t>(static_cast<int>(index) + static_cast<int>(N) + step) % N];
}
}  // namespace

std::optional<RulesChoice> LocalVsRules::apply(SelectAction action) {
    const auto move = [this](int delta) {
        const int count = static_cast<int>(kRulesRowCount);
        row_ = static_cast<RulesRow>((static_cast<int>(row_) + delta + count) % count);
    };
    switch (action) {
        case SelectAction::Up: move(-1); break;
        case SelectAction::Down: move(1); break;
        case SelectAction::Left: change(row_, -1); break;
        case SelectAction::Right: change(row_, 1); break;
        case SelectAction::Accept:
            if (row_ == RulesRow::Continue) return RulesChoice::Continue;
            move(1);
            break;
        case SelectAction::Back: return RulesChoice::Back;
    }
    return std::nullopt;
}

void LocalVsRules::change(RulesRow row, int step) {
    switch (row) {
        case RulesRow::Rounds: values_.rounds_to_win = values_.rounds_to_win == 2 ? 3 : 2; break;
        case RulesRow::EvenStats: values_.even_stats = !values_.even_stats; break;
        case RulesRow::Hp: values_.hp_limit = stepOption(kLocalVsHpLimits, values_.hp_limit, step); break;
        case RulesRow::Damage:
            values_.damage_percent = stepOption(kLocalVsDamagePercents, values_.damage_percent, step);
            break;
        case RulesRow::Tp: values_.infinite_tp = !values_.infinite_tp; break;
        case RulesRow::Ac: values_.ac_limit = !values_.ac_limit; break;
        case RulesRow::Continue: break;
    }
}

const char* LocalVsRules::label(RulesRow row) {
    switch (row) {
        case RulesRow::Rounds: return "Rounds";
        case RulesRow::EvenStats: return "Even Stats";
        case RulesRow::Hp: return "HP";
        case RulesRow::Damage: return "Damage";
        case RulesRow::Tp: return "TP";
        case RulesRow::Ac: return "AC";
        case RulesRow::Continue: return "Continue";
    }
    return "?";
}

std::string LocalVsRules::valueText(RulesRow row) const {
    switch (row) {
        case RulesRow::Rounds: return values_.rounds_to_win == 2 ? "Best of 3" : "Best of 5";
        case RulesRow::EvenStats: return values_.even_stats ? "On" : "Off";
        case RulesRow::Hp: return values_.hp_limit == 0 ? "Full" : std::to_string(values_.hp_limit);
        case RulesRow::Damage: return std::to_string(values_.damage_percent) + "%";
        case RulesRow::Tp: return values_.infinite_tp ? "Infinite" : "Normal";
        case RulesRow::Ac: return values_.ac_limit ? "Balance" : "Chaos";
        case RulesRow::Continue: return "";
    }
    return "";
}

const char* LocalVsRules::note(RulesRow row) {
    switch (row) {
        case RulesRow::Rounds: return "Rounds a player must win to take the set.";
        case RulesRow::EvenStats: return "P2's stats are set to P1's for the whole match.";
        case RulesRow::Hp: return "Both fighters' HP: their own full HP, or capped at this value.";
        case RulesRow::Damage: return "Every hit's damage, scaled. 100% is the game's damage.";
        case RulesRow::Tp: return "Infinite: TP never drops below the most it has been this battle.";
        case RulesRow::Ac: return "Balance: max 5 AC, crits and dodges add. Chaos: the game's own AC.";
        case RulesRow::Continue: return "On to the character select.";
    }
    return "";
}

WeaponCatalog parseWeaponTable(std::string_view text, int* skipped) {
    WeaponCatalog catalog{};
    int bad = 0;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
        if (line.empty()) continue;
        // Three words, then the name (which may hold spaces).
        std::array<std::string_view, 3> words{};
        bool ok = true;
        for (std::string_view& word : words) {
            const std::size_t space = line.find(' ');
            if (space == std::string_view::npos) {
                ok = false;
                break;
            }
            word = line.substr(0, space);
            line = line.substr(space + 1);
        }
        std::uint32_t number = 0;
        std::uint32_t character = 0;
        const auto parse = [](std::string_view word, int radix, std::uint32_t& value) {
            const char* last = word.data() + word.size();
            const auto result = std::from_chars(word.data(), last, value, radix);
            return result.ec == std::errc{} && result.ptr == last;
        };
        ok = ok && parse(words[0], 16, number) && parse(words[1], 10, character) &&
             (words[2] == "0" || words[2] == "1") && !line.empty() && character >= kFirstCharacter &&
             character <= kLudgerGunsList;
        // The optional "<P. ATK>/<A. ATK>" word before the name.
        std::uint32_t p_atk = 0;
        std::uint32_t a_atk = 0;
        if (ok) {
            const std::size_t space = line.find(' ');
            const std::string_view word = line.substr(0, space);
            const std::size_t slash = word.find('/');
            if (space != std::string_view::npos && slash != std::string_view::npos &&
                parse(word.substr(0, slash), 10, p_atk) && parse(word.substr(slash + 1), 10, a_atk)) {
                line = line.substr(space + 1);
            } else {
                p_atk = a_atk = 0;
            }
        }
        if (!ok) {
            ++bad;
            continue;
        }
        WeaponChoices& choices = catalog[character];
        if (words[2] == "1") choices.default_index = choices.options.size();
        choices.options.push_back({number, std::string(line), p_atk, a_atk});
    }
    if (skipped != nullptr) *skipped = bad;
    return catalog;
}

}  // namespace tox2
