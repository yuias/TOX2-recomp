#include "core/versus_labels.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/game_faces.h"
#include "core/log.h"

namespace tox2 {
namespace {

constexpr std::uint32_t kWidth = 448;
constexpr std::uint32_t kHeight = 40;
constexpr std::size_t kLabelBytes = std::size_t{kWidth} * kHeight * 4;  // A8R8G8B8, linear
// The Download Shop entry's label textures by archive hash: plain, then highlighted.
constexpr std::array<std::uint32_t, 2> kLabelHashes = {0xE5681653u, 0x226307F2u};
// Where the index points the labels: far past the end of TLFILE.TLDAT (about 3 GB), so no real entry is there.
constexpr std::uint64_t kVirtualBase = 0x400000000ull;
// FILEHEADER.TOFHDB: hash table (hash, index pairs) from byte 40, its length at byte 12; file records (length,
// stored length, offset: big-endian u64 each) 40 bytes apart from kFileArray.
constexpr std::size_t kFileArray = 1754608;
constexpr std::size_t kFileRecord = 40;

#include "core/versus_label_mask.inc"

struct Labels {
    bool tried = false;
    bool built = false;
    std::array<std::vector<std::uint8_t>, 2> original;
    std::array<std::vector<std::uint8_t>, 2> versus;
};

std::mutex g_mutex;
Labels g_labels;
std::array<std::atomic<bool>, 2> g_served_logged{};

std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}
std::uint64_t be64(const std::uint8_t* p) { return (std::uint64_t{be32(p)} << 32) | be32(p + 4); }
void putBe64(std::uint8_t* p, std::uint64_t value) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

float maskAt(int x, int y) {
    const int mx = x - static_cast<int>(kMaskX);
    const int my = y - static_cast<int>(kMaskY);
    if (mx < 0 || my < 0 || mx >= static_cast<int>(kMaskWidth) || my >= static_cast<int>(kMaskHeight)) return 0.0f;
    return static_cast<float>(kMask[static_cast<std::size_t>(my) * kMaskWidth + static_cast<std::size_t>(mx)]) / 255.0f;
}

// The glow around the letters: the text blurred (Gaussian, sigma 2.2, edges clamped), brightened and capped, as in
// the approved label.
std::vector<float> glowAlpha() {
    constexpr float kSigma = 2.2f;
    constexpr int kRadius = 7;
    std::array<float, 2 * kRadius + 1> kernel{};
    float sum = 0.0f;
    for (int i = -kRadius; i <= kRadius; ++i) {
        kernel[static_cast<std::size_t>(i + kRadius)] = std::exp(-static_cast<float>(i * i) / (2.0f * kSigma * kSigma));
        sum += kernel[static_cast<std::size_t>(i + kRadius)];
    }
    for (float& k : kernel) k /= sum;
    const int w = static_cast<int>(kWidth);
    const int h = static_cast<int>(kHeight);
    std::vector<float> rows(kWidth * kHeight);
    std::vector<float> out(kWidth * kHeight);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float v = 0.0f;
            for (int j = -kRadius; j <= kRadius; ++j) {
                v += kernel[static_cast<std::size_t>(j + kRadius)] * maskAt(std::clamp(x + j, 0, w - 1), y);
            }
            rows[static_cast<std::size_t>(y * w + x)] = v;
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float v = 0.0f;
            for (int j = -kRadius; j <= kRadius; ++j) {
                v += kernel[static_cast<std::size_t>(j + kRadius)] *
                     rows[static_cast<std::size_t>(std::clamp(y + j, 0, h - 1) * w + x)];
            }
            out[static_cast<std::size_t>(y * w + x)] = std::min(1.0f, v * 3.2f) * 0.86f;
        }
    }
    return out;
}

std::uint8_t toByte(float value) { return static_cast<std::uint8_t>(std::clamp(std::lround(value), 0L, 255L)); }

// White letters over a coloured glow. The highlighted label keeps the original's first 40 columns (the gear icon)
// and adds the pink streak, whose strength per row comes from the original's alpha in column 300.
std::vector<std::uint8_t> compose(const std::vector<float>& glow, const std::vector<std::uint8_t>& original_high,
                                  bool highlighted) {
    const std::array<float, 3> colour =
            highlighted ? std::array<float, 3>{255.0f, 12.0f, 105.0f} : std::array<float, 3>{126.0f, 32.0f, 223.0f};
    std::vector<std::uint8_t> out(kLabelBytes);
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        const float streak_row = static_cast<float>(original_high[(std::size_t{y} * kWidth + 300) * 4]) / 98.0f;
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::size_t at = (std::size_t{y} * kWidth + x) * 4;
            if (highlighted && x < 40) {
                std::memcpy(out.data() + at, original_high.data() + at, 4);
                continue;
            }
            float ga = glow[std::size_t{y} * kWidth + x];
            if (highlighted) {
                const float streak = std::clamp(151.0f + 1.175f * (252.0f - static_cast<float>(x)), 0.0f, 255.0f) *
                                     streak_row / 255.0f;
                ga = 1.0f - (1.0f - ga) * (1.0f - streak);
            }
            const float t = maskAt(static_cast<int>(x), static_cast<int>(y));
            const float a = t + ga * (1.0f - t);
            out[at] = a <= 0.0f ? 0 : toByte(a * 255.0f);
            for (std::size_t c = 0; c < 3; ++c) {
                out[at + 1 + c] = a <= 0.0f ? static_cast<std::uint8_t>(colour[c])
                                            : toByte((255.0f * t + colour[c] * ga * (1.0f - t)) / a);
            }
        }
    }
    return out;
}

// Reads the original labels from the player's install and draws the Versus ones. Caller holds g_mutex.
bool ensureBuilt() {
    if (g_labels.tried) return g_labels.built;
    g_labels.tried = true;
    const auto usrdir = gameUsrdir();
    if (!usrdir) {
        logWarn("VERSUS: title labels: no game install found, the entry keeps its original label");
        return false;
    }
    for (std::size_t k = 0; k < kLabelHashes.size(); ++k) {
        auto pixels = readGameFileByHash(*usrdir, kLabelHashes[k]);
        if (!pixels || pixels->size() != kLabelBytes) {
            logWarn("VERSUS: title labels: label {:08X} not readable, the entry keeps its original label",
                    kLabelHashes[k]);
            return false;
        }
        g_labels.original[k] = std::move(*pixels);
    }
    const std::vector<float> glow = glowAlpha();
    g_labels.versus[0] = compose(glow, g_labels.original[1], false);
    g_labels.versus[1] = compose(glow, g_labels.original[1], true);
    g_labels.built = true;
    return true;
}

}  // namespace

void versusLabelsOnHeaderRead(std::uint64_t offset, std::uint8_t* data, std::uint64_t size) {
    if (offset != 0 || size < kFileArray) return;
    const std::uint32_t count = be32(data + 12);
    if (40 + std::uint64_t{count} * 8 > size) return;
    {
        const std::lock_guard lock(g_mutex);
        if (!ensureBuilt()) return;
    }
    int pointed = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* entry = data + 40 + std::size_t{i} * 8;
        const std::uint32_t hash = be32(entry);
        for (std::size_t k = 0; k < kLabelHashes.size(); ++k) {
            if (hash != kLabelHashes[k]) continue;
            const std::uint64_t at = kFileArray + std::uint64_t{be32(entry + 4)} * kFileRecord;
            if (at + 24 > size || be64(data + at) != kLabelBytes) continue;
            putBe64(data + at, kLabelBytes);
            putBe64(data + at + 8, kLabelBytes);
            putBe64(data + at + 16, kVirtualBase + k * kLabelBytes);
            ++pointed;
        }
    }
    logInfo("VERSUS: title labels: {} of 2 index entries pointed at the drawn labels", pointed);
}

std::optional<std::uint64_t> versusLabelsRead(std::uint64_t offset, std::uint8_t* data, std::uint64_t size) {
    if (offset < kVirtualBase) return std::nullopt;
    const std::uint64_t rel = offset - kVirtualBase;
    const std::uint64_t k = rel / kLabelBytes;
    if (k >= kLabelHashes.size()) return std::nullopt;
    const std::lock_guard lock(g_mutex);
    if (!g_labels.built) return std::nullopt;
    const std::vector<std::uint8_t>& src = g_labels.versus[k];
    const std::uint64_t within = rel % kLabelBytes;
    const std::uint64_t n = std::min<std::uint64_t>(size, kLabelBytes - within);
    std::memcpy(data, src.data() + within, static_cast<std::size_t>(n));
    if (!g_served_logged[k].exchange(true)) {
        logInfo("VERSUS: title label {:08X} served", kLabelHashes[k]);
    }
    return n;
}

}  // namespace tox2
