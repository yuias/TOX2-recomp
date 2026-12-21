#include "core/guest_dump.h"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>
#include <thread>
#include <vector>

#include "core/fatal.h"
#include "core/guest_memory.h"
#include "core/log.h"
#include "crypto/host_crypto.h"

namespace tox2 {
namespace {

// Filled before any guest thread runs and only read by the stop hook afterwards.
std::vector<GuestDumpSpec> g_dumps;

bool parseNumber(std::string_view text, std::uint64_t& value) {
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
        base = 16;
    }
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    return !text.empty() && ec == std::errc{} && end == text.data() + text.size();
}

std::string sha256Hex(const std::uint8_t* data, std::size_t size) {
    crypto::Sha256Digest digest{};
    if (!crypto::sha256({data, size}, digest)) return {};
    std::string hex;
    for (const std::uint8_t byte : digest) hex += std::format("{:02x}", byte);
    return hex;
}

void writeDump(const GuestDumpSpec& dump) {
    const std::uint64_t end = static_cast<std::uint64_t>(dump.addr) + dump.size;
    const std::string range = std::format("{:#010x}..{:#010x} -> {}", dump.addr, end, dump.file);
    const GuestMemory& memory = process().memory;
    if (!memory.isCommitted(dump.addr, dump.size)) {
        logInfo("tox2: dump: {} not committed", range);
        return;
    }
    // A copy, so that the hash and the file describe the same bytes while other threads still run.
    const std::vector<std::uint8_t> bytes(memory.base() + dump.addr, memory.base() + end);

    std::ofstream file(dump.file, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) {
        logInfo("tox2: dump: {} write failed", range);
        return;
    }

    std::string text;
    if (dump.size <= 16) {
        text = " bytes";
        for (const std::uint8_t byte : bytes) text += std::format(" {:02x}", byte);
    }
    logInfo("tox2: dump: {} sha256 {}{}", range, sha256Hex(bytes.data(), bytes.size()), text);
}

void writeDumps() {
    for (const GuestDumpSpec& dump : g_dumps) writeDump(dump);
}

// Snapshot state: the counter advances only on the worker thread that writes a snapshot, and the
// flag keeps a second request from starting another while one is still being written.
std::atomic<bool> g_snapshot_running{false};
std::atomic<std::uint32_t> g_snapshot_count{0};

// The logical page the commit bitmap tracks; snapshot runs are built from it.
constexpr std::uint32_t kSnapshotPage = 0x1000;

void writeGuestSnapshot() {
    const std::uint32_t number = g_snapshot_count.fetch_add(1) + 1;
    const std::filesystem::path dir = "snapshots";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const GuestMemory& memory = process().memory;
    const GuestRegion regions[3] = {kMainRegion, kUser1mRegion, kUser64kRegion};
    std::string index = std::format("snapshot {}\n", number);
    std::uint64_t total = 0;
    bool ok = !ec;
    for (const GuestRegion& region : regions) {
        if (!ok) break;
        std::ofstream out(dir / std::format("snap{}_{}.bin", number, region.name), std::ios::binary);
        if (!out) {
            ok = false;
            break;
        }
        index += std::format("region {} {:#010x} {:#010x}\n", region.name, region.begin, region.end);
        // Only committed pages are written: the regions are mostly uncommitted address space, and
        // a full 256 MiB per region would bury the diff in zeros. The index records each run of
        // committed pages, so the bytes in the file map back to guest addresses.
        std::uint64_t offset = 0;
        std::uint32_t addr = region.begin;
        while (addr < region.end) {
            if (!memory.isCommitted(addr, kSnapshotPage)) {
                addr += kSnapshotPage;
                continue;
            }
            const std::uint32_t run = addr;
            while (addr < region.end && memory.isCommitted(addr, kSnapshotPage)) addr += kSnapshotPage;
            const std::uint32_t size = addr - run;
            // A copy, for the same reason as writeDump: the file then describes one moment while
            // other threads still run.
            const std::vector<std::uint8_t> bytes(memory.base() + run, memory.base() + addr);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!out) {
                ok = false;
                break;
            }
            index += std::format("run {:#010x} {:#x} {:#x}\n", run, offset, size);
            offset += size;
            total += size;
        }
        out.close();
        if (!out) ok = false;
    }
    if (ok) {
        std::ofstream index_file(dir / std::format("snap{}.txt", number));
        index_file << index;
        index_file.close();
        ok = static_cast<bool>(index_file);
    }
    if (ok) {
        logInfo("SNAPSHOT: wrote snap{} (3 regions, {} bytes)", number, total);
    } else {
        logInfo("SNAPSHOT: snap{} write failed", number);
    }
    g_snapshot_running.store(false);
}

}  // namespace

std::optional<GuestDumpSpec> parseGuestDumpSpec(std::string_view text, std::string& error) {
    const std::size_t first = text.find(':');
    const std::size_t second = first == std::string_view::npos ? first : text.find(':', first + 1);
    if (second == std::string_view::npos) {
        error = "expected ADDR:SIZE:FILE";
        return std::nullopt;
    }
    std::uint64_t addr = 0;
    std::uint64_t size = 0;
    if (!parseNumber(text.substr(0, first), addr) || addr > 0xFFFFFFFFull) {
        error = "ADDR must be a 32-bit number";
        return std::nullopt;
    }
    if (!parseNumber(text.substr(first + 1, second - first - 1), size) || size == 0 || addr + size > 0x100000000ull) {
        error = "SIZE must be at least 1 and the range must end within the 32-bit guest space";
        return std::nullopt;
    }
    const std::string_view file = text.substr(second + 1);
    if (file.empty()) {
        error = "FILE is empty";
        return std::nullopt;
    }
    return GuestDumpSpec{static_cast<std::uint32_t>(addr), static_cast<std::uint32_t>(size), std::string(file)};
}

bool addGuestDump(GuestDumpSpec spec) {
    if (g_dumps.empty() && !addStopHook(&writeDumps)) return false;
    g_dumps.push_back(std::move(spec));
    return true;
}

namespace {

std::uint32_t readGuestId(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

}  // namespace

namespace {

constexpr std::uint32_t kPartyListCopies[2] = {0x33750028u, 0x337500dcu};

bool partyListValid() {
    const GuestMemory& memory = process().memory;
    for (const std::uint32_t list : kPartyListCopies) {
        if (!memory.isCommitted(list, kPartyListSlots * 4)) return false;
        for (std::uint32_t i = 0; i < kPartyListSlots; i++) {
            if (readGuestId(memory.base() + list + i * 4) > 9) return false;
        }
    }
    return true;
}

}  // namespace

std::optional<std::vector<std::uint32_t>> readPartyList() {
    if (!partyListValid()) return std::nullopt;
    std::vector<std::uint32_t> ids;
    for (std::uint32_t i = 0; i < kPartyListSlots; i++) {
        ids.push_back(readGuestId(process().memory.base() + kPartyListCopies[0] + i * 4));
    }
    return ids;
}

bool writePartyMember(std::uint32_t position, std::uint32_t character) {
    if (position >= kPartyListSlots || character > 9 || !partyListValid()) return false;
    for (const std::uint32_t list : kPartyListCopies) {
        std::uint8_t* p = process().memory.base() + list + position * 4;
        p[0] = 0;
        p[1] = 0;
        p[2] = 0;
        p[3] = static_cast<std::uint8_t>(character);
    }
    logInfo("PARTY: position {} set to character {}", position + 1, character);
    return true;
}
namespace {

constexpr std::uint32_t kCharacterCount = 9;
constexpr std::array<char, 4> kRecordsMagic = {'X', '2', 'C', 'R'};
// Bytes copied on load: everything before the record's trailing container.
constexpr std::uint32_t kCharacterRecordCopyBytes = 0x6fa0u;

std::uint32_t characterRecord(std::uint32_t character) {
    return kCharacterRecordFirst + (character - 1u) * kCharacterRecordStride;
}

// A record is used only when it is committed and carries its own id at +0x08.
bool characterRecordValid(std::uint32_t character) {
    const GuestMemory& memory = process().memory;
    const std::uint32_t record = characterRecord(character);
    return memory.isCommitted(record, kCharacterRecordBytes) &&
           readGuestId(memory.base() + record + 0x08u) == character;
}

}  // namespace

bool saveCharacterRecords(const std::string& path) {
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        if (!characterRecordValid(c)) {
            logInfo("CHARACTERS: record {} not found, nothing saved", c);
            return false;
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(kRecordsMagic.data(), kRecordsMagic.size());
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        const std::uint8_t* p = process().memory.base() + characterRecord(c);
        out.write(reinterpret_cast<const char*>(p), kCharacterRecordBytes);
        logInfo("CHARACTERS: saved {} level {} weapon 0x{:x}", c, readGuestId(p + 0x0cu), readGuestId(p + 0xf0u));
    }
    if (!out) {
        logInfo("CHARACTERS: writing {} failed", path);
        return false;
    }
    logInfo("CHARACTERS: saved 9 records to {}", path);
    return true;
}

bool loadCharacterRecords(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::array<char, 4> magic{};
    std::vector<std::uint8_t> bytes(std::size_t{kCharacterCount} * kCharacterRecordBytes);
    in.read(magic.data(), magic.size());
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in || magic != kRecordsMagic) {
        logInfo("CHARACTERS: {} missing or not a record file", path);
        return false;
    }
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        const std::uint8_t* stored = bytes.data() + std::size_t{c - 1u} * kCharacterRecordBytes;
        if (readGuestId(stored + 0x08u) != c || !characterRecordValid(c)) {
            logInfo("CHARACTERS: record {} does not check out, nothing loaded", c);
            return false;
        }
    }
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        const std::uint8_t* stored = bytes.data() + std::size_t{c - 1u} * kCharacterRecordBytes;
        // The record ends in a container (+0x6fac: type word, count, then begin/end pointers into the game's heap)
        // whose pointers belong to the save that is loaded; copying another save's pointers crashed the game.
        std::memcpy(process().memory.base() + characterRecord(c), stored, kCharacterRecordCopyBytes);
        logInfo("CHARACTERS: loaded {} level {} weapon 0x{:x}", c, readGuestId(stored + 0x0cu),
                readGuestId(stored + 0xf0u));
    }
    return true;
}

bool requestGuestSnapshot() {
    bool expected = false;
    if (!g_snapshot_running.compare_exchange_strong(expected, true)) return false;
    std::thread(&writeGuestSnapshot).detach();
    return true;
}

namespace {

std::atomic<bool> g_pvp_characters{false};
// Set when switching off could not put the save's own records back: memory still holds the loaded ones, so saving
// stays blocked until the game loads a save (pvp80 saved level-200 characters into slot 1 this way).
std::atomic<bool> g_records_unrestored{false};
std::vector<std::uint8_t> g_kept_records;    // the save's own records while PvP characters are on
std::vector<std::uint8_t> g_loaded_records;  // what was loaded, to see whether the save changed since

std::vector<std::uint8_t> copyRecords() {
    std::vector<std::uint8_t> out(std::size_t{kCharacterCount} * kCharacterRecordCopyBytes);
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        std::memcpy(out.data() + std::size_t{c - 1u} * kCharacterRecordCopyBytes,
                    process().memory.base() + characterRecord(c), kCharacterRecordCopyBytes);
    }
    return out;
}

}  // namespace

bool pvpCharactersOn() { return g_pvp_characters.load(); }

bool setPvpCharacters(bool on, const std::string& path) {
    if (on == g_pvp_characters.load()) return true;
    if (on) {
        for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
            if (!characterRecordValid(c)) {
                logInfo("CHARACTERS: record {} not found, PvP characters stay off", c);
                return false;
            }
        }
        std::vector<std::uint8_t> kept = copyRecords();
        if (!loadCharacterRecords(path)) return false;
        g_kept_records = std::move(kept);
        g_loaded_records = copyRecords();
        g_pvp_characters.store(true);
        logInfo("CHARACTERS: PvP characters on");
        return true;
    }
    g_pvp_characters.store(false);
    bool same = true;
    for (std::uint32_t c = 1; c <= kCharacterCount && same; c++) {
        const std::uint8_t* now = process().memory.base() + characterRecord(c);
        const std::uint8_t* loaded = g_loaded_records.data() + std::size_t{c - 1u} * kCharacterRecordCopyBytes;
        same = characterRecordValid(c) && readGuestId(now + 0x0cu) == readGuestId(loaded + 0x0cu) &&
               readGuestId(now + 0xf0u) == readGuestId(loaded + 0xf0u);
    }
    if (!same) {
        logInfo("CHARACTERS: records changed since loading (another save?), the kept ones are not put back; saving stays blocked until a save is loaded");
        g_records_unrestored.store(true);
    } else {
        for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
            std::memcpy(process().memory.base() + characterRecord(c),
                        g_kept_records.data() + std::size_t{c - 1u} * kCharacterRecordCopyBytes,
                        kCharacterRecordCopyBytes);
        }
        logInfo("CHARACTERS: PvP characters off, the save's own characters put back");
    }
    g_kept_records.clear();
    g_loaded_records.clear();
    return true;
}
namespace {

std::vector<std::uint8_t> g_kept_items;  // the table before the first change, empty when unchanged
// Set by any item change and cleared only by loading a save: putting the table back does not take off gear a
// character equipped from the given items (pvp87: Atropos stayed on Ludger after the undo).
bool g_items_touched = false;

std::uint32_t g_item_table = 0;  // where the table was last found
std::chrono::steady_clock::time_point g_item_search_at{};

// The table's header: begin and end pointers around the table, then the size word 0x3970.
bool itemTableAt(std::uint32_t table) {
    const GuestMemory& memory = process().memory;
    if (table < 0x10u || !memory.isCommitted(table - 0x10u, kItemIds * 2u + 0x10u)) return false;
    const std::uint8_t* p = memory.base() + table;
    const std::uint32_t begin = readGuestId(p - 0x10u);
    const std::uint32_t end = readGuestId(p - 0x0cu);
    return readGuestId(p - 0x08u) == 0x3970u && begin < table && table < end;
}

// The table moves between runs (0x33829160 in one, 0x33829190 in the next), so it is searched for near there,
// at most once a second while it is not found.
std::uint32_t itemTable() {
    if (g_item_table != 0 && itemTableAt(g_item_table)) return g_item_table;
    g_item_table = 0;
    const auto now = std::chrono::steady_clock::now();
    if (now < g_item_search_at) return 0;
    g_item_search_at = now + std::chrono::seconds(1);
    for (std::uint32_t table = kItemTable - 0x10000u; table < kItemTable + 0x10000u; table += 0x10u) {
        if (itemTableAt(table)) {
            g_item_table = table;
            logInfo("ITEMS: table at 0x{:x}", table);
            break;
        }
    }
    return g_item_table;
}

}  // namespace

std::optional<std::uint32_t> itemCount(std::uint32_t id) {
    const std::uint32_t table = itemTable();
    if (id >= kItemIds || table == 0) return std::nullopt;
    return process().memory.base()[table + id * 2u];
}

bool setItemCount(std::uint32_t id, std::uint32_t count) {
    const std::uint32_t at = itemTable();
    if (id >= kItemIds || count > 99u || at == 0) return false;
    std::uint8_t* table = process().memory.base() + at;
    if (g_kept_items.empty()) g_kept_items.assign(table, table + kItemIds * 2u);
    g_items_touched = true;
    table[id * 2u] = static_cast<std::uint8_t>(count);
    logInfo("ITEMS: id 0x{:x} count {}", id, count);
    return true;
}

namespace {

constexpr std::uint32_t kLifeBottle = 0x7u;
std::atomic<bool> g_bottle_lent{false};

}  // namespace

bool lendLifeBottle() {
    const std::uint32_t at = itemTable();
    if (at == 0) {
        logInfo("ITEMS: no item table, no Life Bottle lent");
        return false;
    }
    std::uint8_t& count = process().memory.base()[at + kLifeBottle * 2u];
    if (count != 0) return true;
    // Not marked as an item change: the revive uses the bottle up, and returnLifeBottle() takes back an unused one,
    // so the bag ends as it was.
    count = 1;
    g_bottle_lent.store(true);
    logInfo("ITEMS: Life Bottle lent for a round revive");
    return true;
}

void returnLifeBottle() {
    if (!g_bottle_lent.exchange(false)) return;
    const std::uint32_t at = itemTable();
    if (at == 0) return;
    std::uint8_t& count = process().memory.base()[at + kLifeBottle * 2u];
    if (count == 1) {
        count = 0;
        logInfo("ITEMS: lent Life Bottle not used, taken back");
    }
}

namespace {

constexpr std::uint32_t kGearFirst = 0x100u;
constexpr std::uint32_t kGearLast = 0x3ffu;
// Nine of each piece: one per character.
constexpr std::uint8_t kGearCount = 9u;
std::atomic<bool> g_all_gear{false};

}  // namespace

int giveAllGear() {
    const std::uint32_t at = itemTable();
    if (at == 0) return 0;
    std::uint8_t* table = process().memory.base() + at;
    int given = 0;
    for (std::uint32_t id = kGearFirst; id <= kGearLast; ++id) {
        if (table[id * 2u] != 0) continue;
        table[id * 2u] = kGearCount;
        ++given;
    }
    g_all_gear.store(true);
    logInfo("ITEMS: all gear given, {} ids changed", given);
    return given;
}

int removeAllGear() {
    const std::uint32_t at = itemTable();
    if (at == 0) return 0;
    std::uint8_t* table = process().memory.base() + at;
    int removed = 0;
    for (std::uint32_t id = kGearFirst; id <= kGearLast; ++id) {
        if (table[id * 2u] != kGearCount) continue;
        table[id * 2u] = 0;
        ++removed;
    }
    g_all_gear.store(false);
    logInfo("ITEMS: all gear removed, {} ids changed", removed);
    return removed;
}

bool allGearGiven() { return g_all_gear.load(); }

int giveAllItems() {
    constexpr std::uint32_t kConsumableFirst = 0x001u;
    constexpr std::uint32_t kConsumableLast = 0x0ffu;
    const std::uint32_t at = itemTable();
    if (at == 0) return 0;
    std::uint8_t* table = process().memory.base() + at;
    int raised = 0;
    for (std::uint32_t id = kConsumableFirst; id <= kConsumableLast; ++id) {
        if (table[id * 2u] >= kItemStackMax) continue;
        table[id * 2u] = kItemStackMax;
        ++raised;
    }
    logInfo("ITEMS: all items given, {} ids raised to {}", raised, kItemStackMax);
    return raised;
}

bool restoreItems() {
    if (g_kept_items.empty()) return true;
    const std::uint32_t at = itemTable();
    if (at == 0) return false;
    std::memcpy(process().memory.base() + at, g_kept_items.data(), g_kept_items.size());
    g_kept_items.clear();
    logInfo("ITEMS: table put back");
    return true;
}

bool itemsChanged() { return !g_kept_items.empty(); }

namespace {

// Set by a level or EXP change and cleared only by loading a save, like g_items_touched.
bool g_records_touched = false;

std::uint8_t* recordPointer(std::uint32_t character) {
    if (character < 1u || character > 9u) return nullptr;
    const std::uint32_t at = kCharacterRecordFirst + (character - 1u) * kCharacterRecordStride;
    GuestMemory& memory = process().memory;
    if (!memory.isCommitted(at, 0x30u)) return nullptr;
    std::uint8_t* record = memory.base() + at;
    return readGuestId(record + 0x08u) == character ? record : nullptr;
}

void writeGuestWord(std::uint8_t* p, std::uint32_t value) {
    p[0] = static_cast<std::uint8_t>(value >> 24);
    p[1] = static_cast<std::uint8_t>(value >> 16);
    p[2] = static_cast<std::uint8_t>(value >> 8);
    p[3] = static_cast<std::uint8_t>(value);
}

}  // namespace

std::optional<CharacterProgress> characterProgress(std::uint32_t character) {
    const std::uint8_t* record = recordPointer(character);
    if (record == nullptr) return std::nullopt;
    return CharacterProgress{readGuestId(record + 0x0cu), readGuestId(record + 0x20u)};
}

bool setCharacterLevelField(std::uint32_t character, std::uint32_t level) {
    std::uint8_t* record = recordPointer(character);
    if (record == nullptr || level < 1u || level > 200u) return false;
    writeGuestWord(record + 0x0cu, level);
    g_records_touched = true;
    logInfo("CHARACTERS: {} level field set to {}", character, level);
    return true;
}

std::optional<std::vector<std::uint32_t>> readCharacterWords(std::uint32_t character, std::uint32_t offset,
                                                             std::uint32_t count) {
    const std::uint8_t* record = recordPointer(character);
    if (record == nullptr || offset % 4u != 0u || count > kCharacterRecordBytes / 4u ||
        offset > kCharacterRecordBytes - count * 4u) {
        return std::nullopt;
    }
    const std::uint32_t at = kCharacterRecordFirst + (character - 1u) * kCharacterRecordStride + offset;
    if (!process().memory.isCommitted(at, count * 4u)) return std::nullopt;
    std::vector<std::uint32_t> words(count);
    for (std::uint32_t i = 0; i < count; ++i) words[i] = readGuestId(record + offset + i * 4u);
    return words;
}

std::optional<std::uint32_t> readGuestWord(std::uint32_t address) {
    GuestMemory& memory = process().memory;
    if (address % 4u != 0u || !memory.isCommitted(address, 4u)) return std::nullopt;
    return readGuestId(memory.base() + address);
}

namespace {
std::atomic<bool> g_ludger_l1_lock{false};
}  // namespace

void setLudgerL1Lock(bool on) { g_ludger_l1_lock.store(on); }

bool ludgerL1Lock() { return g_ludger_l1_lock.load(); }

bool writeCharacterFields(std::uint32_t character, std::span<const std::pair<std::uint32_t, std::uint32_t>> fields,
                          bool blocks_saving) {
    std::uint8_t* record = recordPointer(character);
    if (record == nullptr) return false;
    const GuestMemory& memory = process().memory;
    const std::uint32_t at = kCharacterRecordFirst + (character - 1u) * kCharacterRecordStride;
    for (const auto& [offset, value] : fields) {
        if (offset > kCharacterRecordBytes - 4u || !memory.isCommitted(at + offset, 4u)) return false;
    }
    for (const auto& [offset, value] : fields) writeGuestWord(record + offset, value);
    if (blocks_saving) g_records_touched = true;
    logInfo("CHARACTERS: {} record fields written ({})", character, fields.size());
    return true;
}

bool setCharacterExp(std::uint32_t character, std::uint32_t exp) {
    std::uint8_t* record = recordPointer(character);
    if (record == nullptr) return false;
    // The game adds each level's growth when the EXP crosses it and never takes growth away, so lowering EXP and
    // crossing the same levels again would add their growth twice.
    const std::uint32_t current = readGuestId(record + 0x20u);
    if (exp <= current) {
        logInfo("CHARACTERS: {} total EXP {} not lowered to {}", character, current, exp);
        return false;
    }
    writeGuestWord(record + 0x20u, exp);
    g_records_touched = true;
    logInfo("CHARACTERS: {} total EXP set to {}", character, exp);
    return true;
}

namespace {

// Every character's EXP curve is Ludger's plus `per_level` for each level plus `offset`, read from each one's status
// screen. Indexed by character id; 0 is unused.
struct ExpCurve {
    std::uint32_t per_level;
    std::uint32_t offset;
};
constexpr std::array<ExpCurve, 10> kExpCurves = {{
        {0u, 0u},
        {10u, 80u},   // 1 Jude
        {12u, 226u},  // 2 Milla
        {15u, 170u},  // 3 Alvin
        {5u, 290u},   // 4 Elize
        {30u, 290u},  // 5 Rowen
        {18u, 114u},  // 6 Leia
        {8u, 34u},    // 7 Gaius
        {24u, 402u},  // 8 Muzet
        {0u, 0u},     // 9 Ludger
}};

// Total EXP at which Ludger reaches each PvP level.
std::optional<std::uint32_t> ludgerLevelStart(std::uint32_t level) {
    switch (level) {
        case 30u: return 27831u;
        case 50u: return 178902u;
        case 100u: return 3938361u;
        default: return std::nullopt;
    }
}

}  // namespace

std::optional<std::uint32_t> pvpLevelExp(std::uint32_t character, std::uint32_t level) {
    if (character < 1u || character > 9u) return std::nullopt;
    const std::optional<std::uint32_t> ludger = ludgerLevelStart(level);
    if (!ludger) return std::nullopt;
    const ExpCurve& curve = kExpCurves[character];
    return *ludger + curve.per_level * level + curve.offset;
}

int levelCharactersTo(std::uint32_t level) {
    // Only characters on the party list: giving EXP to one who has not joined yet crashed the game at the end of
    // the next battle (pvp90), while the same jump for party members levels them normally (pvp91).
    const std::optional<std::vector<std::uint32_t>> party = readPartyList();
    if (!party) return 0;
    int raised = 0;
    for (const std::uint32_t character : *party) {
        if (character == 0u) continue;
        const std::optional<CharacterProgress> progress = characterProgress(character);
        const std::optional<std::uint32_t> target = pvpLevelExp(character, level);
        if (!progress || !target) continue;
        if (progress->level >= level || progress->exp >= *target) continue;
        if (setCharacterExp(character, *target)) ++raised;
    }
    logInfo("CHARACTERS: EXP raised to level {} for {} characters; they level up after the next battle", level, raised);
    return raised;
}

namespace {

std::atomic<bool> g_max_ac_changed{false};
std::atomic<bool> g_max_ac_forgotten{false};

}  // namespace

void setMaxAcChanged(bool changed) { g_max_ac_changed.store(changed); }

bool takeMaxAcForgotten() { return g_max_ac_forgotten.exchange(false); }

namespace {

constexpr std::array<char, 4> kBuildMagic = {'X', '2', 'V', 'B'};
constexpr std::uint32_t kBuildVersion = 1;
constexpr std::size_t kBuildRecordsBytes = std::size_t{kCharacterCount} * kCharacterRecordCopyBytes;
constexpr std::size_t kBuildItemBytes = std::size_t{kItemIds} * 2u;

// FNV-1a over the build's bytes: a short value both players can compare in their logs.
std::uint64_t buildHash(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const std::uint8_t byte : bytes) hash = (hash ^ byte) * 0x100000001b3ull;
    return hash;
}

bool allRecordsValid() {
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        if (!characterRecordValid(c)) {
            logInfo("BUILD: record {} not found", c);
            return false;
        }
    }
    return true;
}

}  // namespace

bool saveVersusBuild(const std::string& path) {
    const std::uint32_t items = itemTable();
    if (!allRecordsValid() || items == 0) {
        logInfo("BUILD: the loaded save's characters or items are not there, no build written");
        return false;
    }
    std::vector<std::uint8_t> bytes = copyRecords();
    const std::uint8_t* table = process().memory.base() + items;
    bytes.insert(bytes.end(), table, table + kBuildItemBytes);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const std::array<std::uint8_t, 4> version = {0, 0, 0, static_cast<std::uint8_t>(kBuildVersion)};
    out.write(kBuildMagic.data(), kBuildMagic.size());
    out.write(reinterpret_cast<const char*>(version.data()), version.size());
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        logInfo("BUILD: writing {} failed", path);
        return false;
    }
    logInfo("BUILD: {} written from the loaded save, hash {:016x}", path, buildHash(bytes));
    return true;
}

bool applyVersusBuild(const std::string& path, std::uint64_t* hash) {
    std::ifstream in(path, std::ios::binary);
    std::array<char, 4> magic{};
    std::array<std::uint8_t, 4> version{};
    std::vector<std::uint8_t> bytes(kBuildRecordsBytes + kBuildItemBytes);
    in.read(magic.data(), magic.size());
    in.read(reinterpret_cast<char*>(version.data()), version.size());
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in || magic != kBuildMagic || version[3] != kBuildVersion || version[0] != 0 || version[1] != 0 ||
        version[2] != 0) {
        logInfo("BUILD: {} missing or not a version {} build", path, kBuildVersion);
        return false;
    }
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        if (readGuestId(bytes.data() + std::size_t{c - 1u} * kCharacterRecordCopyBytes + 0x08u) != c) {
            logInfo("BUILD: record {} in {} does not check out, nothing applied", c, path);
            return false;
        }
    }
    const std::uint32_t items = itemTable();
    if (!allRecordsValid() || items == 0) {
        logInfo("BUILD: the loaded save's characters or items are not there, nothing applied");
        return false;
    }
    for (std::uint32_t c = 1; c <= kCharacterCount; c++) {
        // Only up to the trailing container: its pointers belong to the loaded save (see loadCharacterRecords).
        std::memcpy(process().memory.base() + characterRecord(c),
                    bytes.data() + std::size_t{c - 1u} * kCharacterRecordCopyBytes, kCharacterRecordCopyBytes);
    }
    std::uint8_t* table = process().memory.base() + items;
    if (g_kept_items.empty()) g_kept_items.assign(table, table + kBuildItemBytes);
    std::memcpy(table, bytes.data() + kBuildRecordsBytes, kBuildItemBytes);
    g_records_touched = true;
    g_items_touched = true;
    g_all_gear.store(false);  // the bag is the build's now
    const std::uint64_t value = buildHash(bytes);
    if (hash != nullptr) *hash = value;
    logInfo("BUILD: {} applied, hash {:016x}", path, value);
    return true;
}

bool savingBlocked() {
    return g_pvp_characters.load() || g_records_unrestored.load() || g_items_touched || g_records_touched ||
           g_max_ac_changed.load();
}

namespace {
std::atomic<std::uint32_t> g_save_loads{0};
}  // namespace

std::uint32_t saveLoadCount() { return g_save_loads.load(); }

void saveLoaded() {
    g_save_loads.fetch_add(1);
    if (g_pvp_characters.load()) return;  // a load while on is caught by the level and weapon check when switching off
    g_records_unrestored.store(false);
    g_ludger_l1_lock.store(false);  // the loaded Ludger is the save's own
    g_kept_items.clear();
    g_items_touched = false;
    g_records_touched = false;
    g_all_gear.store(false);  // the loaded bag is the save's own
    g_max_ac_changed.store(false);
    g_max_ac_forgotten.store(true);
}
}  // namespace tox2
