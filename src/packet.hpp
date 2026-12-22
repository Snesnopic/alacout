#ifndef ALACOUT_PACKET_HPP
#define ALACOUT_PACKET_HPP

#include "alac_search.hpp"
#include "alacout.hpp"

#include <cstddef>
#include <cstdint>

namespace alacout::detail {

PacketResult pack_one(const Cookie& cookie, const uint8_t* packet, std::size_t size,
                      const SearchParams& sp, SearchScratch& scratch);

bool same_audio(const Cookie& cookie, const uint8_t* a, std::size_t a_size,
                const uint8_t* b, std::size_t b_size);

} // namespace alacout::detail

#endif // ALACOUT_PACKET_HPP
