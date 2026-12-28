#pragma once

// The title menu's Download Shop entry reads "Versus" in both modes: the title loads its labels while the start
// screen may still be asking for the mode, and picking the entry in Vanilla switches to Versus
// (core/versus_title.cpp). Its two label textures (plain and highlighted) are drawn by the runtime: the text is our
// own artwork, the highlighted version takes the gear icon and the pink streak from the player's own copy of the
// original label. Nothing of the game is shipped and no game file changes.
//
// How: when the game reads the archive index (FILEHEADER.TOFHDB), the two label entries are pointed at offsets past
// the end of TLFILE.TLDAT and marked as stored uncompressed; reads there are answered from memory.

#include <cstdint>
#include <optional>

namespace tox2 {

// A completed read of FILEHEADER.TOFHDB at `offset` into `data`.
void versusLabelsOnHeaderRead(std::uint64_t offset, std::uint8_t* data, std::uint64_t size);

// A read of TLFILE.TLDAT at `offset`: the bytes written to `data` when the range is one of the labels, else nullopt.
std::optional<std::uint64_t> versusLabelsRead(std::uint64_t offset, std::uint8_t* data, std::uint64_t size);

}  // namespace tox2
