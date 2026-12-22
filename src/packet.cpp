#include "packet.hpp"

#include <cstring>
#include <utility>

namespace alacout {

namespace detail {

namespace {

bool same_packet(const Packet& a, const Packet& b) {
    if (a.samples != b.samples || a.elements.size() != b.elements.size()) return false;
    for (std::size_t i = 0; i < a.elements.size(); ++i) {
        const Element& x = a.elements[i];
        const Element& y = b.elements[i];
        if (x.params.tag != y.params.tag || x.params.instance != y.params.instance || x.pcm != y.pcm) return false;
    }
    return true;
}

// a replacement counts only if it is shorter and decodes back to the same samples
bool accept(const Cookie& cookie, const Packet& pk, const std::vector<ElementParams>& params,
            std::size_t limit, std::vector<uint8_t>& out) {
    std::vector<uint8_t> bytes;
    Packet back;
    if (!encode_packet(cookie, pk, params, bytes) || bytes.size() >= limit) return false;
    if (decode_packet(cookie, bytes.data(), bytes.size(), back) != DecodeStatus::ok) return false;
    if (!same_packet(pk, back)) return false;
    out = std::move(bytes);
    return true;
}

} // namespace

PacketResult pack_one(const Cookie& cookie, const uint8_t* packet, std::size_t size,
                      const SearchParams& sp, SearchScratch& scratch) {
    PacketResult r;
    if (size > 0) r.data.assign(packet, packet + size);
    Packet pk;
    if (decode_packet(cookie, packet, size, pk) != DecodeStatus::ok || pk.samples == 0) return r;
    r.parsed = true;

    std::vector<ElementParams> params(pk.elements.size());
    for (std::size_t i = 0; i < params.size(); ++i) {
        search_element(cookie, pk.elements[i], pk.samples, sp, scratch, params[i]);
    }
    r.shrunk = accept(cookie, pk, params, size, r.data);
    if (!r.shrunk) {
        // same parameters, minus any padding or redundant header field
        for (std::size_t i = 0; i < params.size(); ++i) params[i] = pk.elements[i].params;
        r.shrunk = accept(cookie, pk, params, size, r.data);
    }
    return r;
}

bool same_audio(const Cookie& cookie, const uint8_t* a, std::size_t a_size,
                const uint8_t* b, std::size_t b_size) {
    if (a_size == b_size && (a_size == 0 || std::memcmp(a, b, a_size) == 0)) return true;
    Packet pa;
    Packet pb;
    return decode_packet(cookie, a, a_size, pa) == DecodeStatus::ok &&
           decode_packet(cookie, b, b_size, pb) == DecodeStatus::ok && same_packet(pa, pb);
}

} // namespace detail

PacketResult pack_packet(const uint8_t* cookie, std::size_t cookie_size,
                         const uint8_t* packet, std::size_t size, const Config& cfg) {
    detail::Cookie ck;
    if (!detail::parse_cookie(cookie, cookie_size, ck)) {
        PacketResult r;
        if (size > 0) r.data.assign(packet, packet + size);
        return r;
    }
    detail::SearchScratch scratch;
    return detail::pack_one(ck, packet, size, detail::search_params(cfg.effort, cfg.max_order), scratch);
}

bool verify_packet_equal(const uint8_t* cookie, std::size_t cookie_size,
                         const uint8_t* a, std::size_t a_size,
                         const uint8_t* b, std::size_t b_size) {
    if (a_size == b_size && (a_size == 0 || std::memcmp(a, b, a_size) == 0)) return true;
    detail::Cookie ck;
    return detail::parse_cookie(cookie, cookie_size, ck) && detail::same_audio(ck, a, a_size, b, b_size);
}

} // namespace alacout
