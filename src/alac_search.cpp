#include "alac_search.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace alacout::detail {

namespace {

constexpr std::size_t kWeightBlock = 16;
constexpr std::size_t kCostBlock = 512;
constexpr unsigned kEstimateOrder = 8;
constexpr int kCoefLimit = 32000;
constexpr unsigned kWeightDen = 10;        // denominator of the probe that measures block energies
constexpr double kOrderPenalty = 48.0;     // bits per coefficient when ranking orders, 16 of them real
constexpr double kAbortMargin = 1.02;      // a candidate this far behind the best one is dropped
constexpr unsigned kMaxSearchBits = 26;    // wider channels would overflow in the 32-bit predictor

inline uint32_t abs_u32(int32_t v) {
    return v < 0 ? 0u - static_cast<uint32_t>(v) : static_cast<uint32_t>(v);
}

inline int32_t sign_of(int32_t v) { return (v > 0) - (v < 0); }

// b holds the coefficients oldest sample first, so both arrays are walked forward
template <unsigned N>
void adaptive_residual(const int32_t* x, int32_t* out, std::size_t from, std::size_t to, int32_t* b,
                       unsigned den, unsigned bits) {
    const uint32_t half = 1u << (den - 1u);
    const uint32_t round_up = (1u << den) - 1u;
    for (std::size_t j = from; j < to; ++j) {
        const int32_t* h = x + (j - N);
        const uint32_t top = static_cast<uint32_t>(h[-1]);
        int32_t t[N];
        uint32_t sum = half;
        for (unsigned i = 0; i < N; ++i) {
            const uint32_t d = static_cast<uint32_t>(h[i]) - top;
            t[i] = static_cast<int32_t>(d);
            sum += d * static_cast<uint32_t>(b[i]);
        }
        const uint32_t pred = top + static_cast<uint32_t>(static_cast<int32_t>(sum) >> den);
        const int32_t del = sign_extend(static_cast<uint32_t>(x[j]) - pred, bits);
        out[j] = del;
        if (del == 0) continue;
        const int32_t dir = del > 0 ? 1 : -1;
        const uint32_t bias = del > 0 ? 0u : round_up;
        uint32_t left = abs_u32(del);
        uint32_t total = 0;
        for (unsigned i = 0; i < N; ++i) total += (i + 1u) * ((abs_u32(t[i]) + bias) >> den);
        if (total < left) {
            for (unsigned i = 0; i < N; ++i) b[i] += dir * sign_of(t[i]);
            continue;
        }
        for (unsigned i = 0; i < N; ++i) {
            b[i] += dir * sign_of(t[i]);
            const uint32_t step = (i + 1u) * ((abs_u32(t[i]) + bias) >> den);
            if (step >= left) break;
            left -= step;
        }
    }
}

using ResidualKernel = void (*)(const int32_t*, int32_t*, std::size_t, std::size_t, int32_t*, unsigned, unsigned);

template <std::size_t... I>
constexpr std::array<ResidualKernel, sizeof...(I)> make_kernels(std::index_sequence<I...>) {
    return {{&adaptive_residual<static_cast<unsigned>(I) + 1u>...}};
}

constexpr std::array<ResidualKernel, kMaxOrder> kKernels = make_kernels(std::make_index_sequence<kMaxOrder>{});

double dot(const double* a, const double* b, std::size_t n) {
    double acc[8] = {};
    std::size_t i = 0;
    for (; i + 8u <= n; i += 8u) {
        for (std::size_t k = 0; k < 8u; ++k) acc[k] += a[i + k] * b[i + k];
    }
    double s = 0;
    for (; i < n; ++i) s += a[i] * b[i];
    for (double v : acc) s += v;
    return s;
}

struct Family {
    std::array<std::array<double, kMaxOrder>, kMaxOrder + 1u> coef{}; // in units of the predictor, coef[order][k]
    std::array<std::array<double, kMaxOrder>, kMaxOrder + 1u> diff{}; // same, on the differentiated signal
    std::array<double, kMaxOrder + 1u> energy{};
    unsigned solved = 0;
};

struct Candidate {
    uint64_t bits = kNoLimit;
    Predictor pred;
};

} // namespace

struct SearchScratch::Impl {
    std::array<std::vector<int32_t>, 2> sig;
    std::vector<int32_t> res;
    std::vector<int32_t> twice;
    std::vector<double> d;
    std::vector<double> wd;
    std::vector<double> err;
    std::vector<double> weight;
    std::vector<uint64_t> trace;
    std::vector<uint64_t> best_trace;
    std::vector<Family> fam;
    std::array<std::array<double, kMaxOrder + 1u>, kMaxOrder + 1u> cov{};
    std::array<std::array<double, kMaxOrder>, kMaxOrder> chol{};
};

SearchScratch::SearchScratch() : impl_(std::make_unique<Impl>()) {}
SearchScratch::~SearchScratch() = default;

namespace {

using Impl = SearchScratch::Impl;

void differentiate(const int32_t* x, std::size_t n, Impl& s) {
    s.d.resize(n);
    s.d[0] = 0;
    for (std::size_t j = 1; j < n; ++j) s.d[j] = static_cast<double>(x[j]) - static_cast<double>(x[j - 1u]);
}

// ALAC predicts from differences to the oldest sample, which makes order N a plain order-N LPC on the
// first difference: one Cholesky factorisation therefore yields the solution for every order.
void solve(std::size_t n, unsigned max_order, Impl& s, Family& f) {
    const std::size_t start = max_order + 1u;
    const std::size_t len = n - start;
    s.wd.resize(n);
    for (std::size_t j = start; j < n; ++j) s.wd[j] = s.d[j] * s.weight[j / kWeightBlock];
    for (std::size_t a = 0; a <= max_order; ++a) {
        s.cov[0][a] = dot(s.wd.data() + start, s.d.data() + start - a, len);
    }
    // the weight is constant inside a block, so moving down a diagonal only touches block edges
    std::array<std::array<double, kMaxOrder>, kMaxOrder> edge{};
    const auto add_edge = [&](std::size_t at, double q) {
        double v[kMaxOrder];
        for (std::size_t a = 0; a < max_order; ++a) v[a] = s.d[at - 1u - a];
        for (std::size_t a = 0; a < max_order; ++a) {
            const double qa = q * v[a];
            double* row = edge[a].data();
            for (std::size_t b = 0; b < max_order; ++b) row[b] += qa * v[b];
        }
    };
    double prev = 0;
    for (std::size_t j = start; j < n; j = (j / kWeightBlock + 1u) * kWeightBlock) {
        const double w = s.weight[j / kWeightBlock];
        add_edge(j, w - prev);
        prev = w;
    }
    add_edge(n, -prev);
    for (std::size_t a = 0; a < max_order; ++a) {
        for (std::size_t b = a; b < max_order; ++b) s.cov[a + 1u][b + 1u] = s.cov[a][b] + edge[a][b];
    }

    double trace = 0;
    for (std::size_t i = 1; i <= max_order; ++i) trace += s.cov[i][i];
    const double ridge = trace / max_order * 1e-9 + 1e-9;
    double energy = s.cov[0][0];
    std::array<double, kMaxOrder> z{};
    auto& l = s.chol;
    f.solved = 0;
    f.energy[0] = energy;
    for (std::size_t i = 0; i < max_order; ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            double v = s.cov[j + 1u][i + 1u];
            for (std::size_t k = 0; k < j; ++k) v -= l[i][k] * l[j][k];
            l[i][j] = v / l[j][j];
        }
        double v = s.cov[i + 1u][i + 1u] + ridge;
        double y = s.cov[0][i + 1u];
        for (std::size_t k = 0; k < i; ++k) {
            v -= l[i][k] * l[i][k];
            y -= l[i][k] * z[k];
        }
        if (!(v > 0)) return;
        l[i][i] = std::sqrt(v);
        z[i] = y / l[i][i];
        energy -= z[i] * z[i];

        const std::size_t order = i + 1u;
        auto& b = f.diff[order];
        for (std::size_t r = order; r-- > 0;) {
            double q = z[r];
            for (std::size_t k = r + 1u; k < order; ++k) q -= l[k][r] * b[k];
            b[r] = q / l[r][r];
        }
        auto& c = f.coef[order];
        c[0] = 1.0 + b[0];
        for (std::size_t k = 1; k < order; ++k) c[k] = b[k] - b[k - 1u];
        f.energy[order] = energy;
        f.solved = static_cast<unsigned>(order);
    }
}

// squared error per weight block of the static predictor
void block_errors(std::size_t n, unsigned order, unsigned max_order, const Family& f, Impl& s) {
    const std::size_t start = max_order + 1u;
    const std::size_t blocks = (n + kWeightBlock - 1u) / kWeightBlock;
    const auto& b = f.diff[order];
    s.wd.resize(n);
    std::copy(s.d.begin(), s.d.end(), s.wd.begin());
    for (std::size_t k = 0; k < order; ++k) {
        const double bk = b[k];
        const double* src = s.d.data() - (k + 1u) + start;
        double* dst = s.wd.data() + start;
        for (std::size_t j = 0; j < n - start; ++j) dst[j] -= bk * src[j];
    }
    s.err.assign(blocks, 0);
    for (std::size_t j = start; j < n; ++j) s.err[j / kWeightBlock] += s.wd[j] * s.wd[j];
    for (std::size_t i = 0; i < blocks; ++i) {
        const std::size_t lo = std::max(i * kWeightBlock, start);
        const std::size_t hi = std::min((i + 1u) * kWeightBlock, n);
        s.err[i] = hi > lo ? s.err[i] / static_cast<double>(hi - lo) : -1.0;
    }
    for (std::size_t i = blocks; i-- > 0;) {
        if (s.err[i] < 0) s.err[i] = i + 1u < blocks ? s.err[i + 1u] : 0.0;
    }
}

void update_weights(Impl& s) {
    const std::size_t blocks = s.err.size();
    double mean = 0;
    for (double e : s.err) mean += e;
    mean /= static_cast<double>(blocks);
    for (std::size_t i = 0; i < blocks; ++i) {
        const double a = s.err[i > 0 ? i - 1u : 0u];
        const double c = s.err[i + 1u < blocks ? i + 1u : i];
        s.weight[i] = 1.0 / ((a + 2.0 * s.err[i] + c) * 0.25 + 0.5 + mean * 1e-6);
    }
}

double order_score(const Family& f, unsigned order, std::size_t n) {
    return 0.5 * static_cast<double>(n) * std::log2(std::max(f.energy[order], 1e-9)) + kOrderPenalty * order;
}

unsigned best_order(const Family& f, std::size_t n) {
    unsigned best = 1;
    double score = order_score(f, 1, n);
    for (unsigned o = 2; o <= f.solved; ++o) {
        const double v = order_score(f, o, n);
        if (v < score) {
            score = v;
            best = o;
        }
    }
    return best;
}

void flat_weights(std::size_t n, Impl& s) { s.weight.assign(n / kWeightBlock + 1u, 1.0); }

// rough size of a coded signal, to rank stereo matrices without running the adaptive predictor
double estimate_bits(const int32_t* x, std::size_t n, unsigned max_order, Impl& s) {
    const unsigned order = std::min(kEstimateOrder, max_order);
    s.fam.resize(std::max<std::size_t>(s.fam.size(), 1u));
    Family& f = s.fam[0];
    differentiate(x, n, s);
    flat_weights(n, s);
    solve(n, order, s, f);
    if (f.solved == 0) return 0;
    block_errors(n, f.solved, order, f, s);
    update_weights(s);
    solve(n, order, s, f);
    if (f.solved == 0) return 0;
    block_errors(n, f.solved, order, f, s);
    double bits = 0;
    for (std::size_t i = 0; i + 1u < s.err.size(); i += 2u) bits += std::log2((s.err[i] + s.err[i + 1u]) * 0.5 + 0.3);
    return bits * static_cast<double>(kWeightBlock);
}

bool quantise(const Family& f, unsigned order, unsigned den, Predictor& p) {
    const double scale = static_cast<double>(1u << den);
    p.order = order;
    p.den = den;
    for (unsigned k = 0; k < order; ++k) {
        const double q = f.coef[order][k] * scale;
        if (!(std::fabs(q) <= static_cast<double>(kCoefLimit))) return false;
        p.coef[k] = static_cast<int16_t>(std::lround(q));
    }
    return true;
}

class ChannelSearch {
public:
    ChannelSearch(const Cookie& cookie, const SearchParams& sp, Impl& s, const int32_t* x, std::size_t n,
                  unsigned bits, bool checked)
        : cookie_(cookie), sp_(sp), s_(s), x_(x), n_(n), bits_(bits), checked_(checked) {
        s_.res.resize(n);
        s_.twice.resize(n);
        s_.trace.assign(n / kCostBlock + 2u, 0);
        s_.best_trace.assign(n / kCostBlock + 2u, kNoLimit);
    }

    Candidate run(const Predictor* seed) {
        Predictor plain;
        while (!pb_usable(best_.pred.pb_factor)) --best_.pred.pb_factor;
        attempt(plain);
        sweep_pb();
        if (seed && seed->mode == 0u && seed->order <= kMaxOrder) attempt_with_pb(*seed);
        const std::size_t usable = n_ > 8u ? (n_ - 1u) / 4u : 0u;
        const unsigned max_order = static_cast<unsigned>(std::min<std::size_t>(sp_.max_order, usable));
        if (max_order == 0) return best_;

        s_.fam.resize(std::max<std::size_t>(s_.fam.size(), 1u));
        differentiate(x_, n_, s_);
        flat_weights(n_, s_);
        for (unsigned it = 0; it <= sp_.reweights; ++it) {
            Family& f = s_.fam[0];
            solve(n_, max_order, s_, f);
            if (f.solved == 0) break;
            if (it == sp_.reweights) {
                search_orders(f);
            } else {
                adaptive_errors(f, best_order(f, n_));
                update_weights(s_);
            }
        }
        for (unsigned pass = 0; pass < sp_.polish_passes && best_.pred.order > 0; ++pass) {
            if (!polish(max_order)) break;
        }
        for (unsigned pass = 0; pass < sp_.nudge_passes; ++pass) {
            if (!nudge()) break;
        }
        if (sp_.nudge_passes > 0) sweep_pb();
        return best_;
    }

private:
    // block energies of the real, adapting predictor
    void adaptive_errors(const Family& f, unsigned order) {
        Predictor p;
        unsigned den = kWeightDen;
        while (den > 5u && !quantise(f, order, den, p)) --den;
        attempt(p);
        residual_energies(p);
    }

    void residual_energies(const Predictor& p) {
        const unsigned order = p.order;
        predict_fast(x_, s_.res.data(), n_, p, bits_);
        const std::size_t blocks = (n_ + kWeightBlock - 1u) / kWeightBlock;
        s_.err.assign(blocks, 0);
        for (std::size_t j = order + 1u; j < n_; ++j) {
            const double v = s_.res[j];
            s_.err[j / kWeightBlock] += v * v;
        }
        for (double& v : s_.err) v /= static_cast<double>(kWeightBlock);
    }

    void search_orders(const Family& f) {
        std::array<double, kMaxOrder + 1u> score{};
        for (unsigned o = 1; o <= f.solved; ++o) score[o] = order_score(f, o, n_);
        // best ranked orders first, skipping close neighbours of the ones already picked
        std::array<unsigned, kMaxOrder> order{};
        std::array<bool, kMaxOrder + 1u> taken{};
        unsigned count = 0;
        const auto take = [&](unsigned pick) {
            order[count++] = pick;
            const unsigned gap = pick >= 8u ? sp_.order_gap : 1u;
            for (unsigned o = pick - std::min(pick, gap - 1u); o <= std::min(f.solved, pick + gap - 1u); ++o) taken[o] = true;
        };
        while (count < sp_.orders) {
            unsigned pick = 0;
            for (unsigned o = 1; o <= f.solved; ++o) {
                if (!taken[o] && (pick == 0 || score[o] < score[pick])) pick = o;
            }
            if (pick == 0) break;
            take(pick);
        }
        // the ranking ignores overflow and adaptation noise, which both favour low orders
        for (unsigned o : {4u, 2u, 8u, 6u}) {
            if (count < sp_.orders + sp_.low_orders && count < kMaxOrder && o <= f.solved && !taken[o]) take(o);
        }
        unsigned center = 0;
        for (unsigned i = 0; i < count; ++i) {
            uint64_t top_bits = kNoLimit;
            unsigned top_den = center;
            const unsigned lo = i == 0 || center < sp_.den_low + sp_.den_radius ? sp_.den_low : center - sp_.den_radius;
            const unsigned hi = i == 0 ? 15u : std::min(15u, center + sp_.den_radius);
            for (unsigned den = hi + 1u; den-- > lo;) {
                Predictor p;
                if (!quantise(f, order[i], den, p)) continue;
                const uint64_t got = attempt(p);
                if (got < top_bits) {
                    top_bits = got;
                    top_den = den;
                }
            }
            center = top_den;
            if (i == 0) sweep_pb();
        }
        sweep_pb();
    }

    // reweigh by the residual of the winner itself and retry around it
    bool polish(unsigned max_order) {
        const uint64_t before = best_.bits;
        const Predictor from = best_.pred;
        residual_energies(from);
        update_weights(s_);
        Family& f = s_.fam[0];
        solve(n_, max_order, s_, f);
        const unsigned lo = from.order > sp_.polish_radius ? from.order - sp_.polish_radius : 1u;
        for (unsigned o = lo; o <= std::min(f.solved, from.order + sp_.polish_radius); ++o) {
            for (unsigned den = std::max(from.den, 2u) - 1u; den <= std::min(from.den + 1u, 15u); ++den) {
                Predictor p;
                if (quantise(f, o, den, p)) attempt(p);
            }
        }
        if (best_.bits < before) sweep_pb();
        return best_.bits < before;
    }

    bool nudge() {
        const uint64_t before = best_.bits;
        for (unsigned k = 0; k < best_.pred.order; ++k) {
            for (int step : {-32, 32, -8, 8, -2, 2}) {
                Predictor p = best_.pred;
                const int v = p.coef[k] + step;
                if (v < -kCoefLimit || v > kCoefLimit) continue;
                p.coef[k] = static_cast<int16_t>(v);
                attempt(p);
            }
        }
        return best_.bits < before;
    }

    void sweep_pb() {
        const Predictor base = best_.pred;
        predict_fast(x_, s_.res.data(), n_, base, bits_);
        const uint64_t head = 16u + 16u * base.order;
        for (unsigned f = 1; f <= 7u; ++f) {
            if (f == base.pb_factor || !pb_usable(f)) continue;
            const uint64_t got = head + residual_bits(cookie_, s_.res.data(), n_, f, bits_, best_.bits);
            if (got < best_.bits) {
                best_.bits = got;
                best_.pred.pb_factor = f;
            }
        }
        trace_best();
    }

    void attempt_with_pb(const Predictor& p) {
        const unsigned keep = best_.pred.pb_factor;
        if (!pb_usable(p.pb_factor)) return;
        best_.pred.pb_factor = p.pb_factor;
        const uint64_t before = best_.bits;
        attempt(p);
        if (best_.bits == before) best_.pred.pb_factor = keep;
    }

    // the running mean must stay clear of 32-bit wrap-around
    [[nodiscard]] bool pb_usable(unsigned f) const { return cookie_.pb * f / 4u <= 127u; }

    void trace_best() {
        ResidualCost cost(cookie_, best_.pred.pb_factor, bits_);
        std::size_t b = 0;
        for (std::size_t at = 0; at < n_; at += kCostBlock) {
            cost.add(s_.res.data() + at, std::min(kCostBlock, n_ - at));
            s_.best_trace[b++] = cost.partial();
        }
    }

    uint64_t attempt(Predictor p) {
        p.pb_factor = best_.pred.pb_factor;
        std::array<int32_t, kMaxOrder> b{};
        for (unsigned k = 0; k < p.order; ++k) b[p.order - 1u - k] = p.coef[k];
        int32_t* res = s_.res.data();
        const std::size_t first = std::min<std::size_t>(p.order + 1u, n_);
        warm_up(x_, res, n_, p.order, bits_);

        const uint64_t head = 16u + 16u * p.order;
        ResidualCost cost(cookie_, p.pb_factor, bits_);
        std::size_t block = 0;
        for (std::size_t at = 0; at < n_; at += kCostBlock, ++block) {
            const std::size_t to = std::min(at + kCostBlock, n_);
            if (p.order > 0) kKernels[p.order - 1u](x_, res, std::max(at, first), to, b.data(), p.den, bits_);
            cost.add(res + at, to - at);
            const uint64_t sofar = cost.partial();
            s_.trace[block] = sofar;
            if (head + sofar >= best_.bits) return kNoLimit;
            if (block >= 1u && static_cast<double>(sofar) > static_cast<double>(s_.best_trace[block]) * kAbortMargin) {
                return kNoLimit;
            }
        }
        const uint64_t total = head + cost.finish();
        if (total < best_.bits && (!checked_ || predict_strict(x_, s_.twice.data(), n_, p, bits_))) {
            best_.bits = total;
            best_.pred = p;
            s_.best_trace.swap(s_.trace);
        }
        return total;
    }

public:
    static void warm_up(const int32_t* x, int32_t* res, std::size_t n, unsigned order, unsigned bits) {
        res[0] = x[0];
        if (order == 0) {
            std::copy_n(x, n, res);
            return;
        }
        for (std::size_t j = 1; j <= order && j < n; ++j) {
            res[j] = sign_extend(static_cast<uint32_t>(x[j]) - static_cast<uint32_t>(x[j - 1u]), bits);
        }
    }

private:
    const Cookie& cookie_;
    const SearchParams& sp_;
    Impl& s_;
    const int32_t* x_;
    std::size_t n_;
    unsigned bits_;
    bool checked_;
    Candidate best_;
};

struct Mix {
    unsigned bits = 0;
    unsigned res = 0;
};

} // namespace

SearchParams search_params(int effort, unsigned max_order) {
    SearchParams p;
    p.max_order = std::clamp(max_order, 1u, kMaxOrder);
    if (effort <= 1) {
        p.orders = 1;
        p.low_orders = 1;
        p.den_low = 10;
        p.den_radius = 0;
        p.polish_passes = 0;
        p.mix_bits = 4;
        p.stereo_probe = 0;
        p.shift_gate = 5.0;
    } else if (effort == 2) {
        p.orders = 2;
        p.low_orders = 2;
        p.den_radius = 0;
        p.polish_passes = 2;
        p.stereo_probe = 0;
        p.shift_gate = 5.0;
    } else if (effort >= 4) {
        p.reweights = 2;
        p.orders = effort == 4 ? 5u : 10u;
        p.order_gap = effort == 4 ? 4u : 3u;
        p.den_low = effort == 4 ? 7u : 6u;
        p.polish_radius = 3;
        p.mix_bits = effort == 4 ? 6u : 7u;
        p.nudge_passes = effort == 4 ? 1u : 3u;
        p.stereo_full = effort == 4 ? 1u : 2u;
        p.stereo_probe = effort == 4 ? 1u : 2u;
        p.probe_gap = effort == 4 ? 0.25 : 1.0;
        p.shift_gate = effort == 4 ? 6.0 : 6.5;
    }
    return p;
}

void predict_fast(const int32_t* x, int32_t* res, std::size_t n, const Predictor& p, unsigned chan_bits) {
    if (n == 0) return;
    ChannelSearch::warm_up(x, res, n, p.order, chan_bits);
    if (p.order == 0 || p.order >= n) return;
    std::array<int32_t, kMaxOrder> b{};
    for (unsigned k = 0; k < p.order; ++k) b[p.order - 1u - k] = p.coef[k];
    kKernels[p.order - 1u](x, res, p.order + 1u, n, b.data(), p.den, chan_bits);
}

uint64_t search_element(const Cookie& cookie, const Element& e, std::size_t n, const SearchParams& sp,
                        SearchScratch& scratch, ElementParams& best) {
    Impl& s = scratch.impl();
    const ElementParams& orig = e.params;
    const unsigned nch = orig.channels();
    const uint64_t head = 3u + 16u + 4u + (n != cookie.frame_length ? 32u : 0u);

    // an uncompressed element is always possible, except that ffmpeg refuses 32-bit pairs
    const bool raw = nch == 1u || cookie.bit_depth < 32u || orig.escape;
    best = ElementParams{};
    best.tag = orig.tag;
    best.instance = orig.instance;
    best.escape = true;
    uint64_t best_bits = raw ? head + static_cast<uint64_t>(n) * nch * cookie.bit_depth : kNoLimit;

    const unsigned default_shift = cookie.bit_depth == 32u ? 2u : (cookie.bit_depth == 24u ? 1u : 0u);
    unsigned shift = default_shift;
    while (true) {
        uint64_t shift_bits = kNoLimit;
        ElementParams p = best;
        p.escape = false;
        p.shift_bytes = shift;
        const unsigned chan_bits = channel_bits(cookie, p);
        if (chan_bits > kMaxSearchBits) break;
        const uint64_t fixed = head + 16u + static_cast<uint64_t>(n) * nch * shift * 8u;

        std::vector<Mix> mixes;
        if (nch == 2u) {
            const unsigned finest = std::min(std::clamp(sp.mix_bits, 2u, 7u), 31u - chan_bits);
            const auto estimate = [&](Mix m, unsigned q) {
                p.mix_bits = m.bits;
                p.mix_res = m.res;
                split_channels(e, p, n, s.sig);
                return estimate_bits(s.sig[q].data(), n, sp.max_order, s);
            };
            if (n > std::size_t{4} * (kEstimateOrder + 2u)) {
                const double left = estimate({0, 0}, 0);
                const double right = estimate({0, 0}, 1);
                const double side = estimate({2, 4}, 1);
                // weight w in units of 2^-finest: mid = right + w * side; its ends are the plain channels
                const unsigned one = 1u << finest;
                const auto to_mix = [&](unsigned w) {
                    Mix m{finest, w};
                    while (m.bits > 2u && (m.res & 1u) == 0u) {
                        m.bits--;
                        m.res >>= 1u;
                    }
                    return m;
                };
                unsigned at = one;
                double mid = left;
                for (unsigned w = one / 4u; w < one; w += one / 4u) {
                    const double v = estimate(to_mix(w), 0);
                    if (v < mid) {
                        mid = v;
                        at = w;
                    }
                }
                if (right < mid) {
                    mid = right;
                    at = 1;
                }
                for (unsigned step = one / 8u; step > 0; step /= 2u) {
                    const unsigned center = at;
                    for (unsigned w : {center - std::min(center - 1u, step), std::min(one, center + step)}) {
                        if (w == center) continue;
                        const double v = estimate(to_mix(w), 0);
                        if (v < mid) {
                            mid = v;
                            at = w;
                        }
                    }
                }
                mixes.push_back({0, 0});
                mixes.push_back(to_mix(at));
                const double gap = std::fabs(mid + side - left - right);
                if (sp.stereo_probe == 0 || gap > sp.probe_gap * static_cast<double>(n)) {
                    if (mid + side < left + right) std::swap(mixes[0], mixes[1]);
                } else {
                    // settle the ranking with a short run of the real predictor
                    for (unsigned r = 1; r < sp.stereo_probe; ++r) {
                        const unsigned step = std::max(1u, (one * r) >> 4u);
                        if (at > step) mixes.push_back(to_mix(at - step));
                        if (at + step <= one) mixes.push_back(to_mix(at + step));
                    }
                    SearchParams quick = sp;
                    quick.orders = 1;
                    quick.low_orders = 0;
                    quick.reweights = 1;
                    quick.den_low = 10;
                    quick.polish_passes = 0;
                    quick.nudge_passes = 0;
                    const auto probe = [&](const Mix& m, unsigned q) {
                        p.mix_bits = m.bits;
                        p.mix_res = m.res;
                        split_channels(e, p, n, s.sig);
                        return ChannelSearch(cookie, quick, s, s.sig[q].data(), n, chan_bits, false).run(nullptr).bits;
                    };
                    std::vector<std::pair<uint64_t, std::size_t>> rank;
                    rank.reserve(mixes.size());
                    const uint64_t side_bits = probe(mixes[1], 1);
                    for (std::size_t i = 0; i < mixes.size(); ++i) {
                        rank.emplace_back(probe(mixes[i], 0) + (i == 0 ? probe(mixes[0], 1) : side_bits), i);
                    }
                    std::sort(rank.begin(), rank.end());
                    std::vector<Mix> sorted;
                    sorted.reserve(rank.size());
                    for (const auto& r : rank) sorted.push_back(mixes[r.second]);
                    mixes = std::move(sorted);
                }
                if (sp.stereo_full < mixes.size()) mixes.resize(std::max(1u, sp.stereo_full));
            } else {
                mixes = {{0, 0}, {2, 2}, {2, 4}};
            }
        } else {
            mixes.push_back({0, 0});
        }
        if (!orig.escape && shift == orig.shift_bytes) {
            const bool known = std::any_of(mixes.begin(), mixes.end(), [&](const Mix& m) {
                return m.res == orig.mix_res && (m.res == 0u || m.bits == orig.mix_bits);
            });
            if (!known && sp.stereo_full > 2u) mixes.push_back({orig.mix_bits, orig.mix_res});
        }

        for (const Mix& m : mixes) {
            p.mix_bits = m.bits;
            p.mix_res = m.res;
            split_channels(e, p, n, s.sig);
            const bool same = !orig.escape && shift == orig.shift_bytes && m.res == orig.mix_res &&
                              (m.res == 0u || m.bits == orig.mix_bits);
            uint64_t bits = fixed;
            for (unsigned q = 0; q < nch; ++q) {
                const Predictor* seed = same ? &orig.ch[q] : nullptr;
                Candidate c = ChannelSearch(cookie, sp, s, s.sig[q].data(), n, chan_bits, false).run(seed);
                // rare: the winner relies on 32-bit wrap-around, so search again refusing those
                if (!predict_strict(s.sig[q].data(), s.res.data(), n, c.pred, chan_bits)) {
                    c = ChannelSearch(cookie, sp, s, s.sig[q].data(), n, chan_bits, true).run(seed);
                }
                bits += c.bits;
                p.ch[q] = c.pred;
            }
            shift_bits = std::min(shift_bits, bits);
            if (bits < best_bits) {
                best_bits = bits;
                best = p;
            }
        }
        // raw low bytes only waste bits when the coded part is already small
        const double coded = static_cast<double>(shift_bits - fixed) / (static_cast<double>(n) * nch);
        if (shift == 0 || coded > sp.shift_gate) break;
        --shift;
    }
    return best_bits;
}

} // namespace alacout::detail
