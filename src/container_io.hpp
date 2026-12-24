#ifndef ALACOUT_CONTAINER_IO_HPP
#define ALACOUT_CONTAINER_IO_HPP

#include "container.hpp"
#include "temp_file.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>

namespace alacout::container {

constexpr std::size_t kIoBuffer = 1u << 20u;

struct Extent {
    uint64_t offset = 0;
    uint32_t size = 0;
};

inline bool read_at(std::ifstream& in, uint64_t offset, void* dst, std::size_t len) {
    if (len == 0) return true;
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset));
    in.read(static_cast<char*>(dst), static_cast<std::streamsize>(len));
    return static_cast<bool>(in);
}

inline bool copy_range(std::ifstream& in, detail::TempFile& out, uint64_t start, uint64_t len,
                       std::vector<char>& buf) {
    buf.resize(kIoBuffer);
    while (len > 0) {
        const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(len, buf.size()));
        if (!read_at(in, start, buf.data(), n) || !out.write(buf.data(), n)) return false;
        start += n;
        len -= n;
    }
    return true;
}

inline bool all_zero(const uint8_t* p, std::size_t len) {
    return std::all_of(p, p + len, [](uint8_t v) { return v == 0; });
}

// padding may only be dropped or ignored when nothing is stored in it
inline bool zero_range(std::ifstream& in, uint64_t start, uint64_t len) {
    Bytes buf(static_cast<std::size_t>(std::min<uint64_t>(len, kIoBuffer)));
    while (len > 0) {
        const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(len, buf.size()));
        if (!read_at(in, start, buf.data(), n) || !all_zero(buf.data(), n)) return false;
        start += n;
        len -= n;
    }
    return true;
}

inline bool same_range(std::ifstream& a, uint64_t at_a, std::ifstream& b, uint64_t at_b, uint64_t len,
                       std::vector<char>& ba, std::vector<char>& bb) {
    ba.resize(kIoBuffer);
    bb.resize(kIoBuffer);
    while (len > 0) {
        const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(len, ba.size()));
        if (!read_at(a, at_a, ba.data(), n) || !read_at(b, at_b, bb.data(), n)) return false;
        if (std::memcmp(ba.data(), bb.data(), n) != 0) return false;
        at_a += n;
        at_b += n;
        len -= n;
    }
    return true;
}

inline bool same_bytes(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream fa(a, std::ios::binary | std::ios::ate);
    std::ifstream fb(b, std::ios::binary | std::ios::ate);
    if (!fa || !fb || fa.tellg() != fb.tellg()) return false;
    const std::streamoff size = fa.tellg();
    std::vector<char> ba;
    std::vector<char> bb;
    return size >= 0 && same_range(fa, 0, fb, 0, static_cast<uint64_t>(size), ba, bb);
}

// Samples [first, first + count) read into one buffer.
inline bool read_window(std::ifstream& in, const std::vector<Extent>& samples, std::size_t first,
                        std::size_t count, Bytes& store, std::vector<View>& views) {
    std::size_t total = 0;
    for (std::size_t i = 0; i < count; ++i) total += samples[first + i].size;
    store.resize(total);
    views.resize(count);
    std::size_t at = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const Extent& e = samples[first + i];
        if (!read_at(in, e.offset, store.data() + at, e.size)) return false;
        views[i] = {store.data() + at, e.size};
        at += e.size;
    }
    return true;
}

// Runs the codec over every sample; replaced[i] stays empty where the original is kept.
inline bool repack_samples(std::ifstream& in, const std::vector<Extent>& samples, const Bytes& config,
                           const SampleCodec& codec, const Options& opt, const Parallel& parallel,
                           std::vector<Bytes>& replaced) {
    replaced.assign(samples.size(), {});
    Bytes store;
    std::vector<View> views;
    for (std::size_t first = 0; first < samples.size(); first += opt.window) {
        const std::size_t count = std::min(opt.window, samples.size() - first);
        if (!read_window(in, samples, first, count, store, views)) return false;
        parallel((count + opt.batch - 1u) / opt.batch, [&](std::size_t b) {
            const std::size_t lo = b * opt.batch;
            const std::size_t n = std::min(opt.batch, count - lo);
            codec.repack(config, n, views.data() + lo, replaced.data() + first + lo);
        });
        for (std::size_t i = first; i < first + count; ++i) {
            if (replaced[i].size() >= samples[i].size) replaced[i].clear();
        }
    }
    return true;
}

inline bool same_samples(std::ifstream& fa, const std::vector<Extent>& a, std::ifstream& fb,
                         const std::vector<Extent>& b, const Bytes& config, const SampleCodec& codec,
                         const Options& opt, const Parallel& parallel) {
    if (a.size() != b.size()) return false;
    Bytes sa;
    Bytes sb;
    std::vector<View> va;
    std::vector<View> vb;
    for (std::size_t first = 0; first < a.size(); first += opt.window) {
        const std::size_t count = std::min(opt.window, a.size() - first);
        if (!read_window(fa, a, first, count, sa, va) || !read_window(fb, b, first, count, sb, vb)) return false;
        std::atomic<bool> same{true};
        parallel((count + opt.batch - 1u) / opt.batch, [&](std::size_t batch) {
            const std::size_t lo = batch * opt.batch;
            const std::size_t hi = std::min(lo + opt.batch, count);
            for (std::size_t i = lo; i < hi && same.load(std::memory_order_relaxed); ++i) {
                if (!codec.equal(config, va[i], vb[i])) same.store(false, std::memory_order_relaxed);
            }
        });
        if (!same.load()) return false;
    }
    return true;
}

} // namespace alacout::container

#endif // ALACOUT_CONTAINER_IO_HPP
