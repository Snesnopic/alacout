#ifndef ALACOUT_ALAC_SEARCH_HPP
#define ALACOUT_ALAC_SEARCH_HPP

#include "alac_codec.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace alacout::detail {

struct SearchParams {
    unsigned max_order = kMaxOrder;
    unsigned reweights = 1;     // energy-reweighted least squares iterations
    unsigned orders = 4;        // best ranked predictor orders tried
    unsigned low_orders = 4;    // low orders tried whatever their rank
    unsigned order_gap = 5;     // distance between the orders tried, from order 8 up
    unsigned den_low = 8;       // smallest denominator tried
    unsigned den_radius = 1;    // denominators around the best one, after the first order
    unsigned polish_passes = 8; // new solutions around the winner, weighed by its own residual
    unsigned polish_radius = 1;
    unsigned nudge_passes = 0; // refinement of single coefficients
    unsigned mix_bits = 5;     // stereo weight resolution
    unsigned stereo_full = 1;  // stereo matrices searched in full
    unsigned stereo_probe = 1; // 0: trust the estimate; n: compare n-1 weights on each side as well
    double probe_gap = 0.2;    // bits per sample; a wider estimated gap needs no comparison
    double shift_gate = 6.0;   // coded bits per sample below which fewer raw low bytes are tried
};

constexpr int kMinEffort = 1;
constexpr int kMaxEffort = 5;

SearchParams search_params(int effort, unsigned max_order);

// Scratch memory, one per worker. Holds no state that affects results.
class SearchScratch {
public:
    SearchScratch();
    ~SearchScratch();
    SearchScratch(const SearchScratch&) = delete;
    SearchScratch& operator=(const SearchScratch&) = delete;

    struct Impl;
    [[nodiscard]] Impl& impl() { return *impl_; }

private:
    std::unique_ptr<Impl> impl_;
};

// Best parameters found for one element, never worse than its original ones. Returns its size in bits.
uint64_t search_element(const Cookie& cookie, const Element& e, std::size_t n, const SearchParams& sp,
                        SearchScratch& scratch, ElementParams& best);

// Residual through the fast 32-bit path, identical to predict_strict whenever that one succeeds.
void predict_fast(const int32_t* x, int32_t* res, std::size_t n, const Predictor& p, unsigned chan_bits);

} // namespace alacout::detail

#endif // ALACOUT_ALAC_SEARCH_HPP
