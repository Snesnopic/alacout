#ifndef ALACOUT_CONTAINER_HPP
#define ALACOUT_CONTAINER_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// What a container rewriter needs from a codec and from its caller. Nothing here knows about ALAC.
namespace alacout::container {

struct View {
    const uint8_t* data = nullptr;
    std::size_t size = 0;
};

using Bytes = std::vector<uint8_t>;
using Parallel = std::function<void(std::size_t, const std::function<void(std::size_t)>&)>;

struct SampleCodec {
    // Reads the decoder configuration out of a whole sample entry (ISOBMFF), or out of the 'desc'
    // payload followed by the cookie (CAF). False for tracks of any other codec.
    std::function<bool(View description, Bytes& config)> probe;
    // Fills out[i] with a shorter equivalent of in[i], or leaves it empty. Called from several threads.
    std::function<void(const Bytes& config, std::size_t count, const View* in, Bytes* out)> repack;
    // True when two samples decode to the same thing. Called from several threads.
    std::function<bool(const Bytes& config, View a, View b)> equal;
};

struct Options {
    bool strip_padding = false;
    std::size_t batch = 8;     // samples per unit of parallel work
    std::size_t window = 4096; // samples held in memory as read
};

enum class Outcome : uint8_t {
    written,
    unchanged, // nothing to gain, output not touched
    refused,   // layout not supported or damaged, see error
    failed     // i/o error, see error
};

struct Report {
    Outcome outcome = Outcome::failed;
    std::string error;
    uint64_t input_bytes = 0;
    uint64_t output_bytes = 0;
    uint64_t tracks = 0;
    uint64_t padding_bytes = 0;
};

} // namespace alacout::container

#endif // ALACOUT_CONTAINER_HPP
