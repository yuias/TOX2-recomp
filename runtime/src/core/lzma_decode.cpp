#include "core/lzma_decode.h"

#include <array>

// The decoder follows the LZMA format as described in the LZMA SDK's specification (lzma-specification.txt):
// a range decoder, adaptive bit probabilities, literal coding with the previous byte's context, and the
// match/rep state machine.

namespace tox2 {
namespace {

constexpr int kNumBitModelTotalBits = 11;
constexpr std::uint32_t kBitModelTotal = 1u << kNumBitModelTotalBits;
constexpr int kNumMoveBits = 5;
constexpr std::uint16_t kProbInit = kBitModelTotal / 2;
constexpr std::uint32_t kTopValue = 1u << 24;
constexpr int kNumStates = 12;
constexpr int kNumPosBitsMax = 4;
constexpr int kNumLenToPosStates = 4;
constexpr int kNumAlignBits = 4;
constexpr int kStartPosModelIndex = 4;
constexpr int kEndPosModelIndex = 14;
constexpr int kNumFullDistances = 1 << (kEndPosModelIndex >> 1);
constexpr int kMatchMinLen = 2;

class RangeDecoder {
public:
    explicit RangeDecoder(std::span<const std::uint8_t> input) : input_(input) {
        // The first byte is always 0; the next four start the code.
        if (input_.size() < 5 || input_[0] != 0) {
            corrupted_ = true;
            return;
        }
        pos_ = 1;
        for (int i = 0; i < 4; ++i) code_ = (code_ << 8) | next();
        if (code_ == range_) corrupted_ = true;
    }

    bool corrupted() const { return corrupted_; }

    std::uint32_t decodeDirect(int bits) {
        std::uint32_t result = 0;
        while (bits-- > 0) {
            range_ >>= 1;
            code_ -= range_;
            const std::uint32_t t = 0u - (code_ >> 31);
            code_ += range_ & t;
            if (code_ == range_) corrupted_ = true;
            normalize();
            result = (result << 1) + (t + 1);
        }
        return result;
    }

    unsigned decodeBit(std::uint16_t& prob) {
        const std::uint32_t bound = (range_ >> kNumBitModelTotalBits) * prob;
        unsigned symbol = 0;
        if (code_ < bound) {
            prob = static_cast<std::uint16_t>(prob + ((kBitModelTotal - prob) >> kNumMoveBits));
            range_ = bound;
        } else {
            prob = static_cast<std::uint16_t>(prob - (prob >> kNumMoveBits));
            code_ -= bound;
            range_ -= bound;
            symbol = 1;
        }
        normalize();
        return symbol;
    }

private:
    std::uint8_t next() {
        if (pos_ >= input_.size()) {
            corrupted_ = true;
            return 0;
        }
        return input_[pos_++];
    }
    void normalize() {
        if (range_ < kTopValue) {
            range_ <<= 8;
            code_ = (code_ << 8) | next();
        }
    }

    std::span<const std::uint8_t> input_;
    std::size_t pos_ = 0;
    std::uint32_t range_ = 0xffffffffu;
    std::uint32_t code_ = 0;
    bool corrupted_ = false;
};

unsigned bitTreeDecode(std::uint16_t* probs, int num_bits, RangeDecoder& rc) {
    unsigned m = 1;
    for (int i = 0; i < num_bits; ++i) m = (m << 1) + rc.decodeBit(probs[m]);
    return m - (1u << num_bits);
}

unsigned bitTreeReverseDecode(std::uint16_t* probs, int num_bits, RangeDecoder& rc) {
    unsigned m = 1;
    unsigned symbol = 0;
    for (int i = 0; i < num_bits; ++i) {
        const unsigned bit = rc.decodeBit(probs[m]);
        m = (m << 1) + bit;
        symbol |= bit << i;
    }
    return symbol;
}

struct LenDecoder {
    std::uint16_t choice = kProbInit;
    std::uint16_t choice2 = kProbInit;
    std::array<std::array<std::uint16_t, 1 << 3>, 1 << kNumPosBitsMax> low{};
    std::array<std::array<std::uint16_t, 1 << 3>, 1 << kNumPosBitsMax> mid{};
    std::array<std::uint16_t, 1 << 8> high{};

    LenDecoder() {
        for (auto& tree : low) tree.fill(kProbInit);
        for (auto& tree : mid) tree.fill(kProbInit);
        high.fill(kProbInit);
    }

    unsigned decode(RangeDecoder& rc, unsigned pos_state) {
        if (rc.decodeBit(choice) == 0) return bitTreeDecode(low[pos_state].data(), 3, rc);
        if (rc.decodeBit(choice2) == 0) return 8 + bitTreeDecode(mid[pos_state].data(), 3, rc);
        return 16 + bitTreeDecode(high.data(), 8, rc);
    }
};

}  // namespace

bool lzmaDecodeRaw(std::span<const std::uint8_t> props, std::span<const std::uint8_t> input, std::size_t output_size,
                   std::vector<std::uint8_t>& output) {
    output.clear();
    if (props.size() < 5 || props[0] >= 9 * 5 * 5) return false;
    const unsigned lc = props[0] % 9;
    const unsigned lp = (props[0] / 9) % 5;
    const unsigned pb = props[0] / 45;
    output.reserve(output_size);

    std::vector<std::uint16_t> literal_probs(static_cast<std::size_t>(0x300) << (lc + lp), kProbInit);
    std::array<std::array<std::uint16_t, 1 << 6>, kNumLenToPosStates> pos_slot{};
    for (auto& tree : pos_slot) tree.fill(kProbInit);
    std::array<std::uint16_t, 1 + kNumFullDistances - kEndPosModelIndex> pos_decoders{};
    pos_decoders.fill(kProbInit);
    std::array<std::uint16_t, 1 << kNumAlignBits> align{};
    align.fill(kProbInit);
    std::array<std::uint16_t, kNumStates << kNumPosBitsMax> is_match{};
    std::array<std::uint16_t, kNumStates> is_rep{};
    std::array<std::uint16_t, kNumStates> is_rep_g0{};
    std::array<std::uint16_t, kNumStates> is_rep_g1{};
    std::array<std::uint16_t, kNumStates> is_rep_g2{};
    std::array<std::uint16_t, kNumStates << kNumPosBitsMax> is_rep0_long{};
    for (auto* probs : {&is_rep, &is_rep_g0, &is_rep_g1, &is_rep_g2}) probs->fill(kProbInit);
    is_match.fill(kProbInit);
    is_rep0_long.fill(kProbInit);
    LenDecoder len_decoder;
    LenDecoder rep_len_decoder;

    RangeDecoder rc(input);
    if (rc.corrupted()) return false;
    unsigned state = 0;
    std::uint32_t rep0 = 0;
    std::uint32_t rep1 = 0;
    std::uint32_t rep2 = 0;
    std::uint32_t rep3 = 0;
    const unsigned pb_mask = (1u << pb) - 1;
    const unsigned lp_mask = (1u << lp) - 1;

    while (output.size() < output_size) {
        const unsigned pos_state = static_cast<unsigned>(output.size()) & pb_mask;
        if (rc.decodeBit(is_match[(state << kNumPosBitsMax) + pos_state]) == 0) {
            const unsigned prev = output.empty() ? 0u : output.back();
            const unsigned lit_state = ((static_cast<unsigned>(output.size()) & lp_mask) << lc) + (prev >> (8 - lc));
            std::uint16_t* probs = &literal_probs[static_cast<std::size_t>(0x300) * lit_state];
            unsigned symbol = 1;
            if (state >= 7) {
                unsigned match_byte = output[output.size() - rep0 - 1];
                do {
                    const unsigned match_bit = (match_byte >> 7) & 1;
                    match_byte <<= 1;
                    const unsigned bit = rc.decodeBit(probs[((1 + match_bit) << 8) + symbol]);
                    symbol = (symbol << 1) | bit;
                    if (match_bit != bit) break;
                } while (symbol < 0x100);
            }
            while (symbol < 0x100) symbol = (symbol << 1) | rc.decodeBit(probs[symbol]);
            output.push_back(static_cast<std::uint8_t>(symbol - 0x100));
            state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
            if (rc.corrupted()) return false;
            continue;
        }

        unsigned len = 0;
        if (rc.decodeBit(is_rep[state]) != 0) {
            if (output.empty()) return false;
            if (rc.decodeBit(is_rep_g0[state]) == 0) {
                if (rc.decodeBit(is_rep0_long[(state << kNumPosBitsMax) + pos_state]) == 0) {
                    // Short rep: one byte from distance rep0.
                    state = state < 7 ? 9 : 11;
                    output.push_back(output[output.size() - rep0 - 1]);
                    continue;
                }
            } else {
                std::uint32_t dist = 0;
                if (rc.decodeBit(is_rep_g1[state]) == 0) {
                    dist = rep1;
                } else {
                    if (rc.decodeBit(is_rep_g2[state]) == 0) {
                        dist = rep2;
                    } else {
                        dist = rep3;
                        rep3 = rep2;
                    }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            len = rep_len_decoder.decode(rc, pos_state);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2;
            rep2 = rep1;
            rep1 = rep0;
            len = len_decoder.decode(rc, pos_state);
            state = state < 7 ? 7 : 10;
            const unsigned len_state = len < kNumLenToPosStates - 1 ? len : kNumLenToPosStates - 1;
            const unsigned slot = bitTreeDecode(pos_slot[len_state].data(), 6, rc);
            if (slot < kStartPosModelIndex) {
                rep0 = slot;
            } else {
                const int direct_bits = static_cast<int>((slot >> 1) - 1);
                std::uint32_t dist = (2u | (slot & 1u)) << direct_bits;
                if (slot < kEndPosModelIndex) {
                    dist += bitTreeReverseDecode(&pos_decoders[dist - slot], direct_bits, rc);
                } else {
                    dist += rc.decodeDirect(direct_bits - kNumAlignBits) << kNumAlignBits;
                    dist += bitTreeReverseDecode(align.data(), kNumAlignBits, rc);
                }
                rep0 = dist;
            }
            if (rep0 == 0xffffffffu) break;  // end marker
        }
        len += kMatchMinLen;
        if (rep0 >= output.size()) return false;
        for (unsigned i = 0; i < len && output.size() < output_size; ++i) {
            output.push_back(output[output.size() - rep0 - 1]);
        }
        if (rc.corrupted()) return false;
    }
    return output.size() == output_size;
}

}  // namespace tox2
