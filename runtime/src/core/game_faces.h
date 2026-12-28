#pragma once

// The characters' portraits, read from the player's own game install while the runtime runs and kept in memory
// only. Each is the menus' texture GUI_MNU_COM_CHARA<nn>_TOX2 (nn = character - 1, as in the Artes menu): a 152x104
// picture, head and shoulders.

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace tox2 {

inline constexpr int kFaceCount = 10;  // GUI_MNU_COM_CHARA00_TOX2 .. 09_TOX2
inline constexpr std::uint32_t kFaceWidth = 152;
inline constexpr std::uint32_t kFaceHeight = 104;

inline constexpr std::uint32_t kFaceAtlasWidth = kFaceWidth * kFaceCount;

// All portraits side by side: kFaceAtlasWidth wide, 104 high, RGBA8. A portrait the install lacks stays
// transparent. The Versus HUD pieces may be added below them (appendVersusHudArt), which makes the atlas taller.

struct FaceAtlas {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    std::uint32_t present = 0;  // bit n: portrait n was read
};

// `usrdir` holds FILEHEADER.TOFHDB and TLFILE.TLDAT. Nullopt when neither file can be read or no face is found.
std::optional<FaceAtlas> loadFaceAtlas(const std::filesystem::path& usrdir);

// One arte a character can put on an arte button: its attack number (what the arte slots and use counts hold), the
// weapon it belongs to (Ludger: 1 dual swords, 2 hammer, 3 guns; 0 for everyone else), its TP cost and its name.
struct ArteInfo {
    std::uint16_t attack = 0;
    std::uint8_t weapon = 0;
    std::uint16_t tp = 0;
    std::string name;
};
// Each playable character's artes (index = character id, 1 Jude .. 9 Ludger), in the arte database's order. Mystic
// Artes and Chromatus are left out: they have no arte button slot.
struct ArteCatalog {
    std::array<std::vector<ArteInfo>, 10> artes;
};

// Reads the catalog from the install: the arte database (BTLDB $61C84D2A) and the names from its string table
// (the English patch's names when it is applied). Nullopt when the database cannot be read. Names come from the
// player's own files and are never shipped.
std::optional<ArteCatalog> loadArteCatalog(const std::filesystem::path& usrdir);

// One archive file by its name hash, inflated when stored compressed. Nullopt when it cannot be read.
std::optional<std::vector<std::uint8_t>> readGameFileByHash(const std::filesystem::path& usrdir, std::uint32_t hash);

// The install's USRDIR on the host, through the VFS: the hdd install first, then the disc folder.
std::optional<std::filesystem::path> gameUsrdir();

}  // namespace tox2
