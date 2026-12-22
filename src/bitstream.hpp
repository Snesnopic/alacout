#ifndef ALACOUT_BITSTREAM_HPP
#define ALACOUT_BITSTREAM_HPP

#include "bytes.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace alacout::detail {

inline unsigned lead_zeros(uint32_t x) {
    if (x == 0) return 32u;
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long idx = 0;
    _BitScanReverse(&idx, x);
    return 31u - static_cast<unsigned>(idx);
#else
    return static_cast<unsigned>(__builtin_clz(x));
#endif
}

inline int32_t sign_extend(uint32_t v, unsigned bits) {
    const unsigned s = 32u - bits;
    return static_cast<int32_t>(v << s) >> s;
}

// The caller guarantees kPad readable bytes after the payload.
class BitReader {
public:
    static constexpr std::size_t kPad = 16;

    BitReader(const uint8_t* data, std::size_t bytes) : data_(data), end_(bytes * 8u) {}

    [[nodiscard]] std::size_t pos() const { return pos_; }
    [[nodiscard]] std::size_t left() const { return pos_ < end_ ? end_ - pos_ : 0u; }
    [[nodiscard]] bool overrun() const { return pos_ > end_; }

    // at least 57 valid bits, left aligned; zero past the end
    [[nodiscard]] uint64_t peek() const {
        if (pos_ >= end_) return 0;
        return read_be64(data_ + (pos_ >> 3u)) << (pos_ & 7u);
    }
    void skip(std::size_t n) { pos_ += n; }

    uint32_t read(unsigned n) {
        if (n == 0) return 0;
        const uint32_t v = static_cast<uint32_t>(peek() >> (64u - n));
        pos_ += n;
        return v;
    }

private:
    const uint8_t* data_;
    std::size_t end_;
    std::size_t pos_ = 0;
};

class BitWriter {
public:
    void reserve(std::size_t bytes) { buf_.reserve(bytes); }

    void write(uint32_t v, unsigned n) {
        if (n == 0) return;
        if (n < 32u) v &= (1u << n) - 1u;
        acc_ = (acc_ << n) | v;
        fill_ += n;
        while (fill_ >= 8u) {
            fill_ -= 8u;
            buf_.push_back(static_cast<uint8_t>((acc_ >> fill_) & 0xFFu));
        }
    }

    [[nodiscard]] std::size_t bits() const { return buf_.size() * 8u + fill_; }

    std::vector<uint8_t> finish() {
        if (fill_ > 0) write(0, 8u - fill_);
        return std::move(buf_);
    }

private:
    std::vector<uint8_t> buf_;
    uint64_t acc_ = 0;
    unsigned fill_ = 0;
};

} // namespace alacout::detail

#endif // ALACOUT_BITSTREAM_HPP
