// Compares two files packet by packet with Apple's reference decoder, which is not part of this
// repository: see ALACOUT_APPLE_ALAC_DIR in CMakeLists.txt. Only for files that are not damaged.
#include "alac_codec.hpp"
#include "alacout.hpp"
#include "caf.hpp"
#include "isobmff.hpp"

#include <ALACBitUtilities.h>
#include <ALACDecoder.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#include <vector>

using namespace alacout;
using container::Bytes;
using container::View;

namespace {

struct Counts {
    std::atomic<uint64_t> packets{0};
    std::atomic<uint64_t> changed{0};
    std::atomic<uint64_t> refused{0}; // by apple, in both files alike
    std::atomic<uint64_t> bad{0};
};

bool probe(View d, Bytes& config) {
    for (std::size_t at = 8; at + 24u <= d.size; ++at) {
        detail::Cookie ck;
        const bool atom = at >= 12u && std::memcmp(d.data + at - 8, "alac", 4) == 0;
        if ((atom || at == 32u) && detail::parse_cookie(d.data + at, 24, ck)) {
            config.assign(d.data + at, d.data + at + 24);
            return true;
        }
    }
    return false;
}

struct Decoded {
    int32_t status = 0;
    uint32_t samples = 0;
    Bytes pcm;
    bool operator==(const Decoded& o) const { return status == o.status && samples == o.samples && pcm == o.pcm; }
};

std::size_t sample_bytes(unsigned depth) { return depth == 16u ? 2u : (depth == 32u ? 4u : 3u); }

Decoded apple_decode(const Bytes& config, const detail::Cookie& ck, View packet) {
    Decoded out;
    Bytes cookie = config;
    Bytes data(packet.data, packet.data + packet.size);
    data.resize(packet.size + 16u);
    ALACDecoder decoder;
    out.status = decoder.Init(cookie.data(), static_cast<uint32_t>(cookie.size()));
    if (out.status != 0) return out;
    out.pcm.resize(std::size_t{ck.frame_length} * ck.channels * sample_bytes(ck.bit_depth));
    BitBuffer bits;
    BitBufferInit(&bits, data.data(), static_cast<uint32_t>(packet.size));
    out.status = decoder.Decode(&bits, out.pcm.data(), ck.frame_length, ck.channels, &out.samples);
    out.pcm.resize(std::size_t{out.samples} * ck.channels * sample_bytes(ck.bit_depth));
    return out;
}

// what our own decoder makes of the packet, in the same layout
bool own_decode(const detail::Cookie& ck, View packet, Bytes& pcm) {
    detail::Packet pk;
    if (detail::decode_packet(ck, packet.data, packet.size, pk) != detail::DecodeStatus::ok) return false;
    const std::size_t width = sample_bytes(ck.bit_depth);
    pcm.assign(std::size_t{pk.samples} * ck.channels * width, 0);
    std::size_t c = 0;
    for (const auto& e : pk.elements) {
        for (unsigned q = 0; q < e.params.channels(); ++q, ++c) {
            for (std::size_t i = 0; i < pk.samples; ++i) {
                const uint32_t v = static_cast<uint32_t>(e.pcm[q][i]) << (ck.bit_depth == 20u ? 4u : 0u);
                for (std::size_t b = 0; b < width; ++b) {
                    pcm[(i * ck.channels + c) * width + b] = static_cast<uint8_t>((v >> (8u * b)) & 0xFFu);
                }
            }
        }
    }
    return true;
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "Usage: apple_reference <original> <repacked>\n");
        return EXIT_FAILURE;
    }
    Counts n;
    container::SampleCodec codec;
    codec.probe = probe;
    codec.equal = [&n](const Bytes& config, View a, View b) {
        detail::Cookie ck;
        if (!detail::parse_cookie(config.data(), config.size(), ck)) return false;
        n.packets++;
        if (a.size != b.size || std::memcmp(a.data, b.data, a.size) != 0) n.changed++;
        const Decoded x = apple_decode(config, ck, a);
        const Decoded y = apple_decode(config, ck, b);
        if (x.status != 0) n.refused++;
        Bytes own;
        const bool ok = x == y && (x.status != 0 || !own_decode(ck, b, own) || own == y.pcm);
        if (!ok) n.bad++;
        return true; // keep going, bad packets are counted
    };
    const container::Parallel two = [](std::size_t count, const std::function<void(std::size_t)>& body) {
        std::thread other([&] { for (std::size_t i = 1; i < count; i += 2u) body(i); });
        for (std::size_t i = 0; i < count; i += 2u) body(i);
        other.join();
    };
    const std::filesystem::path a = std::filesystem::u8path(argv[1]);
    const std::filesystem::path b = std::filesystem::u8path(argv[2]);
    const bool caf = detect_format(a) == ContainerFormat::caf;
    const bool same = caf ? caf::equal(a, b, codec, {}, two) : isobmff::equal(a, b, codec, {}, two);
    const bool ok = same && n.bad == 0 && n.packets > 0;
    std::printf("%s %llu packets, %llu changed, %llu refused by both, %llu different\n", ok ? "ok" : "FAIL",
                static_cast<unsigned long long>(n.packets), static_cast<unsigned long long>(n.changed),
                static_cast<unsigned long long>(n.refused), static_cast<unsigned long long>(n.bad));
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
