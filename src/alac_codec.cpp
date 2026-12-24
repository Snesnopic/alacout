#include "alac_codec.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace alacout::detail {

namespace {

constexpr unsigned kQbShift = 9;
constexpr uint32_t kQb = 1u << kQbShift;
constexpr uint32_t kMeanClamp = 0xFFFFu;
constexpr uint32_t kFoldedMin = 0xFFFFFFFFu; // int32 minimum, which Apple decodes as 0
constexpr unsigned kMaxPrefix = 9;
constexpr unsigned kZeroRunBits = 16;
constexpr uint32_t kZeroRunMax = 65535;

constexpr unsigned kTagSce = 0;
constexpr unsigned kTagCpe = 1;
constexpr unsigned kTagLfe = 3;
constexpr unsigned kTagEnd = 7;

struct RiceStep {
    uint32_t m;
    unsigned k;
};

// adaptive golomb state shared by reader, writer and cost
struct RiceState {
    uint32_t mean;
    uint32_t pb;
    unsigned kb;

    [[nodiscard]] RiceStep value_code() const {
        const unsigned k = std::min(31u - lead_zeros((mean >> kQbShift) + 3u), kb);
        return {(1u << k) - 1u, k};
    }
    [[nodiscard]] RiceStep run_code() const {
        const unsigned k = lead_zeros(mean) - 24u + ((mean + 16u) >> 6u);
        return {((1u << k) - 1u) & ((1u << kb) - 1u), k};
    }
    [[nodiscard]] bool run_follows() const { return (mean << 2u) < kQb; }

    // ffmpeg limits k to kb and takes another k for a zero mean, Apple does neither
    [[nodiscard]] bool run_agrees() const { return mean != 0u && run_code().k <= kb; }
    // ffmpeg clamps the mean on coded + zmode, Apple on coded alone
    static bool update_agrees(uint32_t coded, uint32_t zmode) {
        return coded > kMeanClamp || coded + zmode <= kMeanClamp;
    }

    void update(uint32_t coded, uint32_t zmode) {
        mean = pb * (coded + zmode) + mean - ((pb * mean) >> kQbShift);
        if (coded > kMeanClamp) mean = kMeanClamp;
    }
};

RiceState initial_state(const Cookie& c, unsigned pb_factor) {
    return {c.mb, (c.pb * pb_factor) / 4u, c.kb};
}

uint32_t read_code(BitReader& br, RiceStep s, unsigned raw_bits) {
    const uint64_t w = br.peek();
    const uint32_t inv = ~static_cast<uint32_t>(w >> 32u);
    const unsigned prefix = lead_zeros(inv);
    if (prefix >= kMaxPrefix) {
        br.skip(kMaxPrefix);
        return br.read(raw_bits);
    }
    if (s.k == 1u) {
        br.skip(prefix + 1u);
        return prefix;
    }
    const uint32_t v = static_cast<uint32_t>((w << (prefix + 1u)) >> (64u - s.k));
    const uint32_t base = prefix * s.m;
    if (v >= 2u) {
        br.skip(prefix + 1u + s.k);
        return base + v - 1u;
    }
    br.skip(prefix + s.k);
    return base;
}

DecodeStatus read_residual(BitReader& br, const Cookie& c, int32_t* out, std::size_t n, unsigned pb_factor,
                           unsigned chan_bits) {
    RiceState st = initial_state(c, pb_factor);
    uint32_t zmode = 0;
    std::size_t i = 0;
    while (i < n) {
        if (br.overrun()) return DecodeStatus::corrupt;
        const uint32_t v = read_code(br, st.value_code(), chan_bits);
        const uint32_t folded = v + zmode;
        if (folded == kFoldedMin) return DecodeStatus::ambiguous;
        const uint32_t mag = (folded >> 1u) + (folded & 1u);
        out[i++] = static_cast<int32_t>((folded & 1u) ? 0u - mag : mag);
        if (!RiceState::update_agrees(v, zmode)) return DecodeStatus::ambiguous;
        st.update(v, zmode);
        zmode = 0;
        if (st.run_follows() && i < n) {
            if (!st.run_agrees()) return DecodeStatus::ambiguous;
            const uint32_t run = read_code(br, st.run_code(), kZeroRunBits);
            if (run > n - i) return DecodeStatus::corrupt;
            std::fill_n(out + i, run, 0);
            i += run;
            zmode = run < kZeroRunMax ? 1u : 0u;
            st.mean = 0;
        }
    }
    return br.overrun() ? DecodeStatus::corrupt : DecodeStatus::ok;
}

inline uint32_t fold(int32_t d, uint32_t zmode) {
    const uint32_t mag = d < 0 ? 0u - static_cast<uint32_t>(d) : static_cast<uint32_t>(d);
    return (mag << 1u) - (d < 0 ? 1u : 0u) - zmode;
}

inline unsigned code_length(uint32_t v, RiceStep s, unsigned raw_bits) {
    const unsigned raw = kMaxPrefix + raw_bits;
    if (v >= kMaxPrefix * s.m) return raw;
    const uint32_t q = v / s.m;
    const unsigned len = q + s.k + (v == q * s.m ? 0u : 1u);
    return std::min(len, raw);
}

void write_code(BitWriter& bw, uint32_t v, RiceStep s, unsigned raw_bits) {
    const unsigned raw = kMaxPrefix + raw_bits;
    if (v < kMaxPrefix * s.m) {
        const uint32_t q = v / s.m;
        const uint32_t r = v - q * s.m;
        if (q + s.k + (r ? 1u : 0u) <= raw) {
            bw.write((1u << (q + 1u)) - 2u, q + 1u);
            if (s.k > 1u) {
                if (r) bw.write(r + 1u, s.k);
                else bw.write(0, s.k - 1u);
            }
            return;
        }
    }
    bw.write((1u << kMaxPrefix) - 1u, kMaxPrefix);
    bw.write(v, raw_bits);
}

// false as soon as decoders would disagree
template <typename Value, typename Run>
bool walk_residual(const Cookie& c, const int32_t* res, std::size_t n, unsigned pb_factor,
                   Value&& on_value, Run&& on_run) {
    RiceState st = initial_state(c, pb_factor);
    uint32_t zmode = 0;
    std::size_t i = 0;
    while (i < n) {
        const uint32_t v = fold(res[i++], zmode);
        if (v + zmode == kFoldedMin || !RiceState::update_agrees(v, zmode)) return false;
        if (!on_value(v, st.value_code())) return true;
        st.update(v, zmode);
        zmode = 0;
        if (st.run_follows() && i < n) {
            uint32_t run = 0;
            while (i < n && run < kZeroRunMax && res[i] == 0) {
                ++i;
                ++run;
            }
            if (!st.run_agrees()) return false;
            on_run(run, st.run_code());
            zmode = run < kZeroRunMax ? 1u : 0u;
            st.mean = 0;
        }
    }
    return true;
}

constexpr bool fits32(int64_t v) {
    return v >= std::numeric_limits<int32_t>::min() && v <= std::numeric_limits<int32_t>::max();
}

// one implementation for both directions, 64-bit throughout, refusing any 32-bit overflow
template <bool kDecode>
bool predictor_pass(const int32_t* in, int32_t* out, std::size_t n, const Predictor& p, unsigned bits) {
    if (n == 0) return true;
    const int32_t* x = kDecode ? out : in;
    const std::size_t order = p.order;
    out[0] = in[0];
    if (order == 0) {
        if (out != in) std::copy_n(in, n, out);
        return true;
    }
    const std::size_t warm = order == kDeltaOrder ? n - 1u : std::min<std::size_t>(order, n - 1u);
    int32_t prev = in[0];
    for (std::size_t j = 1; j <= warm; ++j) {
        const int32_t cur = in[j];
        const int64_t v = kDecode ? static_cast<int64_t>(cur) + out[j - 1]
                                  : static_cast<int64_t>(cur) - prev;
        out[j] = sign_extend(static_cast<uint32_t>(v), bits);
        prev = cur;
    }
    if (order == kDeltaOrder) return true;

    // oldest sample first, so both arrays are walked forward
    std::array<int32_t, 32> rev{};
    for (std::size_t k = 0; k < order; ++k) rev[order - 1u - k] = p.coef[k];
    const bool narrow = bits <= 30u;
    const int64_t half = int64_t{1} << (p.den - 1u);
    for (std::size_t j = order + 1u; j < n; ++j) {
        const int32_t* h = x + (j - order);
        const int64_t top = h[-1];
        int64_t sum = half;
        if (narrow) {
            // differences fit in 32 bits here, which leaves only the products and their sum to check
            const int32_t low = h[-1];
            int64_t outside = 0;
            for (std::size_t k = 0; k < order; ++k) {
                const int64_t term = static_cast<int64_t>(h[k] - low) * rev[k];
                outside |= (term + (int64_t{1} << 31)) >> 32;
                sum += term;
            }
            if (outside != 0) return false;
        } else {
            for (std::size_t k = 0; k < order; ++k) {
                const int64_t diff = h[k] - top;
                const int64_t term = diff * rev[k];
                if (!fits32(diff) || !fits32(-diff) || !fits32(term)) return false;
                sum += term;
            }
        }
        if (!fits32(sum) || !fits32(sum - half)) return false;
        const int64_t pred = top + (sum >> p.den);
        int64_t del;
        if (kDecode) {
            del = in[j];
            if (!fits32(pred) || !fits32(pred + del)) return false;
            out[j] = sign_extend(static_cast<uint32_t>(pred + del), bits);
        } else {
            del = sign_extend(static_cast<uint32_t>(in[j] - pred), bits);
            if (!fits32(pred) || !fits32(pred + del)) return false;
            out[j] = static_cast<int32_t>(del);
        }
        if (del == 0) continue;
        const int32_t dir = del > 0 ? 1 : -1;
        for (std::size_t k = 0; k < order; ++k) {
            const int64_t dd = top - h[k];
            const int32_t s = dd > 0 ? 1 : (dd < 0 ? -1 : 0);
            rev[k] -= dir * s;
            if (rev[k] < std::numeric_limits<int16_t>::min() || rev[k] > std::numeric_limits<int16_t>::max()) {
                return false;
            }
            const int64_t step = static_cast<int64_t>(k + 1u) * ((static_cast<int64_t>(dir * s) * dd) >> p.den);
            if (!fits32(step)) return false;
            del -= step;
            if (del * dir <= 0) break;
        }
    }
    return true;
}

bool decode_channel(BitReader& br, const Cookie& c, const Predictor& p, unsigned chan_bits,
                    std::vector<int32_t>& scratch, std::vector<int32_t>& out, std::size_t n,
                    DecodeStatus& status) {
    status = read_residual(br, c, scratch.data(), n, p.pb_factor, chan_bits);
    if (status != DecodeStatus::ok) return false;
    bool ok = true;
    if (p.mode != 0) {
        Predictor delta;
        delta.order = kDeltaOrder;
        ok = predictor_pass<true>(scratch.data(), scratch.data(), n, delta, chan_bits);
    }
    ok = ok && predictor_pass<true>(scratch.data(), out.data(), n, p, chan_bits);
    if (!ok) status = DecodeStatus::ambiguous;
    return ok;
}

DecodeStatus decode_element(BitReader& br, const Cookie& c, unsigned tag, uint32_t& samples, Element& e) {
    ElementParams& p = e.params;
    p.tag = tag;
    p.instance = br.read(4);
    const unsigned unused = br.read(12);
    const bool partial = br.read(1) != 0;
    p.shift_bytes = br.read(2);
    p.escape = br.read(1) != 0;
    const uint32_t n = partial ? br.read(32) : c.frame_length;
    if (br.overrun()) return DecodeStatus::corrupt;
    if (unused != 0 || p.shift_bytes == 3u) return DecodeStatus::unsupported;
    if (n == 0 || n > c.frame_length || (samples != 0 && samples != n)) return DecodeStatus::unsupported;
    samples = n;

    const unsigned nch = p.channels();
    for (unsigned q = 0; q < nch; ++q) e.pcm[q].assign(n, 0);

    if (p.escape) {
        if (p.shift_bytes != 0) return DecodeStatus::unsupported;
        if (br.left() / (static_cast<std::size_t>(c.bit_depth) * nch) < n) return DecodeStatus::corrupt;
        for (std::size_t j = 0; j < n; ++j) {
            for (unsigned q = 0; q < nch; ++q) e.pcm[q][j] = sign_extend(br.read(c.bit_depth), c.bit_depth);
        }
        return DecodeStatus::ok;
    }

    // Apple drops raw low bytes at 16 and 20 bit, ffmpeg uses them
    if (p.shift_bytes != 0u && c.bit_depth < 24u) return DecodeStatus::unsupported;
    const unsigned shift = p.shift_bytes * 8u;
    const unsigned chan_bits = channel_bits(c, p);
    if (chan_bits > 32u) return DecodeStatus::unsupported;
    p.mix_bits = br.read(8);
    p.mix_res = br.read(8);
    for (unsigned q = 0; q < nch; ++q) {
        Predictor& ch = p.ch[q];
        ch.mode = br.read(4);
        ch.den = br.read(4);
        ch.pb_factor = br.read(3);
        ch.order = br.read(5);
        for (unsigned k = 0; k < ch.order; ++k) ch.coef[k] = static_cast<int16_t>(br.read(16));
        // ffmpeg only honours the extra pass for mode 15 and refuses den 0
        if ((ch.mode != 0u && ch.mode != 15u) || ch.den == 0u) return DecodeStatus::unsupported;
        if (ch.order >= c.frame_length) return DecodeStatus::unsupported;
    }
    if (br.overrun()) return DecodeStatus::corrupt;
    // a weight is signed for Apple and unsigned for ffmpeg above 127
    if (nch == 2u && p.mix_res != 0u && (p.mix_bits > 31u || p.mix_res > 127u)) return DecodeStatus::unsupported;

    std::array<std::vector<int32_t>, 2> low;
    if (shift != 0) {
        if (br.left() / (static_cast<std::size_t>(shift) * nch) < n) return DecodeStatus::corrupt;
        for (unsigned q = 0; q < nch; ++q) low[q].resize(n);
        for (std::size_t j = 0; j < n; ++j) {
            for (unsigned q = 0; q < nch; ++q) low[q][j] = static_cast<int32_t>(br.read(shift));
        }
    }

    std::vector<int32_t> scratch(n);
    DecodeStatus status = DecodeStatus::ok;
    for (unsigned q = 0; q < nch; ++q) {
        if (!decode_channel(br, c, p.ch[q], chan_bits, scratch, e.pcm[q], n, status)) return status;
    }

    const unsigned high_bits = c.bit_depth - shift;
    if (nch == 2u) {
        for (std::size_t j = 0; j < n; ++j) {
            int64_t l = e.pcm[0][j];
            int64_t r = e.pcm[1][j];
            if (p.mix_res != 0u) {
                const int64_t prod = static_cast<int64_t>(p.mix_res) * r;
                if (!fits32(prod)) return DecodeStatus::ambiguous;
                l = l + r - (prod >> p.mix_bits);
                r = l - r;
            }
            const int32_t lo = sign_extend(static_cast<uint32_t>(l), high_bits);
            const int32_t ro = sign_extend(static_cast<uint32_t>(r), high_bits);
            if (lo != l || ro != r) return DecodeStatus::ambiguous;
            e.pcm[0][j] = lo;
            e.pcm[1][j] = ro;
        }
    }
    if (shift != 0) {
        for (unsigned q = 0; q < nch; ++q) {
            for (std::size_t j = 0; j < n; ++j) {
                e.pcm[q][j] = static_cast<int32_t>((static_cast<uint32_t>(e.pcm[q][j]) << shift) |
                                                   static_cast<uint32_t>(low[q][j]));
            }
        }
    }
    return DecodeStatus::ok;
}

} // namespace

bool parse_cookie(const uint8_t* data, std::size_t size, Cookie& out) {
    // skip 'frma' / 'alac' atom headers, however they are nested in sequence
    while (size >= 12u) {
        if (std::memcmp(data + 4, "frma", 4) == 0) {
            data += 12;
            size -= 12;
        } else if (std::memcmp(data + 4, "alac", 4) == 0) {
            data += 12;
            size -= 12;
            break;
        } else {
            break;
        }
    }
    if (size < 24u) return false;
    out.frame_length = read_be32(data);
    const unsigned version = data[4];
    out.bit_depth = data[5];
    out.pb = data[6];
    out.mb = data[7];
    out.kb = data[8];
    out.channels = data[9];
    out.sample_rate = read_be32(data + 20);
    const bool depth_ok = out.bit_depth == 16u || out.bit_depth == 20u || out.bit_depth == 24u || out.bit_depth == 32u;
    return version == 0u && depth_ok && out.frame_length >= 1u && out.frame_length <= kMaxFrameLength &&
           out.kb >= 1u && out.kb <= 16u && out.channels >= 1u && out.channels <= 8u;
}

DecodeStatus decode_packet(const Cookie& cookie, const uint8_t* data, std::size_t size, Packet& out) {
    out.samples = 0;
    out.elements.clear();
    out.used_bits = 0;
    std::vector<uint8_t> padded(size + BitReader::kPad, 0);
    if (size > 0) std::memcpy(padded.data(), data, size);
    BitReader br(padded.data(), size);

    unsigned channels = 0;
    while (true) {
        const unsigned tag = br.read(3);
        if (br.overrun()) return DecodeStatus::corrupt;
        if (tag == kTagEnd) break;
        if (tag != kTagSce && tag != kTagCpe && tag != kTagLfe) return DecodeStatus::unsupported;
        channels += tag == kTagCpe ? 2u : 1u;
        if (channels > cookie.channels) return DecodeStatus::corrupt;
        out.elements.emplace_back();
        const DecodeStatus st = decode_element(br, cookie, tag, out.samples, out.elements.back());
        if (st != DecodeStatus::ok) return st;
    }
    if (channels != cookie.channels) return DecodeStatus::unsupported;
    out.used_bits = br.pos();
    // only zero padding may follow the END tag
    for (std::size_t i = (out.used_bits + 7u) / 8u; i < size; ++i) {
        if (data[i] != 0) return DecodeStatus::unsupported;
    }
    return DecodeStatus::ok;
}

uint64_t residual_bits(const Cookie& cookie, const int32_t* res, std::size_t n, unsigned pb_factor,
                       unsigned chan_bits, uint64_t limit) {
    uint64_t total = 0;
    const bool ok = walk_residual(cookie, res, n, pb_factor,
                                  [&](uint32_t v, RiceStep s) {
                                      total += code_length(v, s, chan_bits);
                                      return total < limit;
                                  },
                                  [&](uint32_t run, RiceStep s) { total += code_length(run, s, kZeroRunBits); });
    return ok ? total : kRefused;
}

ResidualCost::ResidualCost(const Cookie& cookie, unsigned pb_factor, unsigned chan_bits)
    : mean_(cookie.mb), pb_((cookie.pb * pb_factor) / 4u), kb_(cookie.kb), raw_bits_(chan_bits) {}

void ResidualCost::close_run() {
    const RiceState st{mean_, pb_, kb_};
    refused_ = refused_ || !st.run_agrees();
    total_ += code_length(run_, st.run_code(), kZeroRunBits);
    zmode_ = run_ < kZeroRunMax ? 1u : 0u;
    run_ = 0;
    in_run_ = false;
    mean_ = 0;
}

void ResidualCost::add(const int32_t* res, std::size_t n) {
    std::size_t i = 0;
    uint64_t total = total_;
    while (i < n) {
        if (in_run_) {
            while (i < n && res[i] == 0 && run_ < kZeroRunMax) {
                ++i;
                ++run_;
            }
            if (i == n && run_ < kZeroRunMax) break;
            total_ = total;
            close_run();
            total = total_;
            continue;
        }
        RiceState st{mean_, pb_, kb_};
        uint32_t zmode = zmode_;
        // only the first value after a run has zmode set
        refused_ = refused_ || !RiceState::update_agrees(fold(res[i], zmode), zmode);
        while (i < n) {
            const uint32_t v = fold(res[i++], zmode);
            total += code_length(v, st.value_code(), raw_bits_);
            st.update(v, zmode);
            zmode = 0;
            if (st.run_follows()) {
                in_run_ = true;
                break;
            }
        }
        mean_ = st.mean;
        zmode_ = zmode;
    }
    total_ = total;
}

uint64_t ResidualCost::finish() {
    // the run code is only present when samples follow, which the last add() cannot know
    if (in_run_ && run_ > 0) close_run();
    return partial();
}

bool write_residual(BitWriter& bw, const Cookie& cookie, const int32_t* res, std::size_t n,
                    unsigned pb_factor, unsigned chan_bits) {
    return walk_residual(cookie, res, n, pb_factor,
                         [&](uint32_t v, RiceStep s) {
                             write_code(bw, v, s, chan_bits);
                             return true;
                         },
                         [&](uint32_t run, RiceStep s) { write_code(bw, run, s, kZeroRunBits); });
}

bool predict_strict(const int32_t* x, int32_t* res, std::size_t n, const Predictor& p, unsigned chan_bits) {
    return predictor_pass<false>(x, res, n, p, chan_bits);
}

void split_channels(const Element& src, const ElementParams& p, std::size_t n,
                    std::array<std::vector<int32_t>, 2>& out) {
    const unsigned shift = p.shift_bytes * 8u;
    const unsigned nch = p.channels();
    for (unsigned q = 0; q < nch; ++q) out[q].resize(n);
    if (nch == 1u || p.mix_res == 0u) {
        for (unsigned q = 0; q < nch; ++q) {
            for (std::size_t j = 0; j < n; ++j) out[q][j] = src.pcm[q][j] >> shift;
        }
        return;
    }
    const int32_t weight = static_cast<int32_t>(p.mix_res);
    for (std::size_t j = 0; j < n; ++j) {
        const int32_t l = src.pcm[0][j] >> shift;
        const int32_t r = src.pcm[1][j] >> shift;
        const int32_t v = l - r;
        out[0][j] = r + static_cast<int32_t>((static_cast<int64_t>(weight) * v) >> p.mix_bits);
        out[1][j] = v;
    }
}

bool encode_packet(const Cookie& cookie, const Packet& pk, const std::vector<ElementParams>& params,
                   std::vector<uint8_t>& out) {
    if (params.size() != pk.elements.size()) return false;
    const std::size_t n = pk.samples;
    BitWriter bw;
    bw.reserve(n * cookie.channels * ((cookie.bit_depth + 7u) / 8u) + 64u);
    std::array<std::vector<int32_t>, 2> sig;
    std::array<std::vector<int32_t>, 2> res;

    for (std::size_t i = 0; i < params.size(); ++i) {
        const ElementParams& p = params[i];
        const Element& e = pk.elements[i];
        const unsigned nch = p.channels();
        const bool partial = n != cookie.frame_length;
        bw.write(p.tag, 3);
        bw.write(p.instance, 4);
        bw.write(0, 12);
        bw.write(partial ? 1u : 0u, 1);
        bw.write(p.escape ? 0u : p.shift_bytes, 2);
        bw.write(p.escape ? 1u : 0u, 1);
        if (partial) bw.write(static_cast<uint32_t>(n), 32);
        if (p.escape) {
            for (std::size_t j = 0; j < n; ++j) {
                for (unsigned q = 0; q < nch; ++q) bw.write(static_cast<uint32_t>(e.pcm[q][j]), cookie.bit_depth);
            }
            continue;
        }

        const unsigned chan_bits = channel_bits(cookie, p);
        split_channels(e, p, n, sig);
        bw.write(p.mix_bits, 8);
        bw.write(p.mix_res, 8);
        for (unsigned q = 0; q < nch; ++q) {
            const Predictor& ch = p.ch[q];
            res[q].resize(n);
            if (!predict_strict(sig[q].data(), res[q].data(), n, ch, chan_bits)) return false;
            if (ch.mode != 0u) {
                Predictor delta;
                delta.order = kDeltaOrder;
                std::vector<int32_t> twice(n);
                if (!predict_strict(res[q].data(), twice.data(), n, delta, chan_bits)) return false;
                res[q].swap(twice);
            }
            bw.write(ch.mode, 4);
            bw.write(ch.den, 4);
            bw.write(ch.pb_factor, 3);
            bw.write(ch.order, 5);
            for (unsigned k = 0; k < ch.order; ++k) bw.write(static_cast<uint16_t>(ch.coef[k]), 16);
        }
        if (p.shift_bytes != 0u) {
            const unsigned shift = p.shift_bytes * 8u;
            for (std::size_t j = 0; j < n; ++j) {
                for (unsigned q = 0; q < nch; ++q) bw.write(static_cast<uint32_t>(e.pcm[q][j]), shift);
            }
        }
        for (unsigned q = 0; q < nch; ++q) {
            if (!write_residual(bw, cookie, res[q].data(), n, p.ch[q].pb_factor, chan_bits)) return false;
        }
    }
    bw.write(kTagEnd, 3);
    out = bw.finish();
    return true;
}

} // namespace alacout::detail
