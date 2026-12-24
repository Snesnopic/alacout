#ifndef ALACOUT_ALAC_CODEC_HPP
#define ALACOUT_ALAC_CODEC_HPP

#include "bitstream.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace alacout::detail {

constexpr unsigned kMaxOrder = 30;
constexpr unsigned kDeltaOrder = 31; // plain first-order delta, no coefficients
constexpr uint32_t kMaxFrameLength = 1u << 16u;
constexpr uint64_t kNoLimit = std::numeric_limits<uint64_t>::max();
constexpr uint64_t kRefused = uint64_t{1} << 62u; // cost of a residual that decoders read differently

struct Cookie {
    uint32_t frame_length = 0;
    unsigned bit_depth = 0;
    unsigned pb = 0;
    unsigned mb = 0;
    unsigned kb = 0;
    unsigned channels = 0;
    uint32_t sample_rate = 0;
};

// Accepts the bare 24-byte config, the 'alac' atom and the QuickTime 'frma'+'alac' wrapping.
bool parse_cookie(const uint8_t* data, std::size_t size, Cookie& out);

struct Predictor {
    unsigned mode = 0; // 0, or 15 for the extra delta pass
    unsigned den = 9;
    unsigned pb_factor = 4;
    unsigned order = 0;
    std::array<int16_t, 32> coef{}; // coef[0] weighs the most recent sample
};

struct ElementParams {
    unsigned tag = 0; // 0 SCE, 1 CPE, 3 LFE
    unsigned instance = 0;
    unsigned shift_bytes = 0;
    bool escape = false;
    unsigned mix_bits = 0;
    unsigned mix_res = 0;
    std::array<Predictor, 2> ch{};

    [[nodiscard]] unsigned channels() const { return tag == 1u ? 2u : 1u; }
};

struct Element {
    ElementParams params;
    std::array<std::vector<int32_t>, 2> pcm; // sign-extended at the cookie bit depth
};

struct Packet {
    uint32_t samples = 0;
    std::vector<Element> elements;
    std::size_t used_bits = 0; // up to and including the END tag
};

enum class DecodeStatus : uint8_t {
    ok,
    unsupported, // legal or not, something this library leaves alone
    corrupt,
    ambiguous // decoders may disagree: predictor overflow, or a residual only some of them follow
};

DecodeStatus decode_packet(const Cookie& cookie, const uint8_t* data, std::size_t size, Packet& out);

// Bits taken by the residual, any value >= limit as soon as limit is reached, or kRefused.
uint64_t residual_bits(const Cookie& cookie, const int32_t* res, std::size_t n, unsigned pb_factor,
                       unsigned chan_bits, uint64_t limit = kNoLimit);

// Same count, fed in pieces.
class ResidualCost {
public:
    ResidualCost(const Cookie& cookie, unsigned pb_factor, unsigned chan_bits);

    void add(const int32_t* res, std::size_t n);
    // bits so far, without the zero run still open
    [[nodiscard]] uint64_t partial() const { return refused_ ? kRefused : total_; }
    uint64_t finish();

private:
    void close_run();

    uint64_t total_ = 0;
    uint32_t mean_;
    uint32_t pb_;
    unsigned kb_;
    unsigned raw_bits_;
    uint32_t zmode_ = 0;
    uint32_t run_ = 0;
    bool in_run_ = false;
    bool refused_ = false;
};

// False for a residual that decoders read differently.
bool write_residual(BitWriter& bw, const Cookie& cookie, const int32_t* res, std::size_t n,
                    unsigned pb_factor, unsigned chan_bits);

// False when a sum leaves int32 or a coefficient leaves int16: such streams are never written.
bool predict_strict(const int32_t* x, int32_t* res, std::size_t n, const Predictor& p, unsigned chan_bits);

// Splits an element into the two (or one) signals the predictor sees.
void split_channels(const Element& src, const ElementParams& p, std::size_t n,
                    std::array<std::vector<int32_t>, 2>& out);

// Serialises every element with the given parameters; false when a parameter set is not safe.
bool encode_packet(const Cookie& cookie, const Packet& pk, const std::vector<ElementParams>& params,
                   std::vector<uint8_t>& out);

inline unsigned channel_bits(const Cookie& c, const ElementParams& p) {
    return c.bit_depth - p.shift_bytes * 8u + p.channels() - 1u;
}

} // namespace alacout::detail

#endif // ALACOUT_ALAC_CODEC_HPP
