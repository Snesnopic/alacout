#ifndef ALACOUT_BYTES_HPP
#define ALACOUT_BYTES_HPP

#include <cstdint>

namespace alacout::detail {

inline uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint32_t>(p[0]) << 8u) | static_cast<uint32_t>(p[1]));
}

inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
}

inline uint64_t read_be64(const uint8_t* p) {
    return (static_cast<uint64_t>(read_be32(p)) << 32u) | static_cast<uint64_t>(read_be32(p + 4));
}

inline void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void write_be64(uint8_t* p, uint64_t v) {
    write_be32(p, static_cast<uint32_t>(v >> 32u));
    write_be32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

} // namespace alacout::detail

#endif // ALACOUT_BYTES_HPP
