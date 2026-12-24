#ifndef ALACOUT_HPP
#define ALACOUT_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string_view>
#include <vector>

namespace alacout {

enum class MessageLevel : uint8_t { info, warning, error };

using MessageSink = std::function<void(MessageLevel, std::string_view)>;
using ParallelFor = std::function<void(std::size_t, const std::function<void(std::size_t)>&)>;

enum class ContainerFormat : uint8_t { unknown, isobmff, caf };

struct Config {
    unsigned max_threads = 0; // 0 = one per core; ignored when parallel_for is set
    ParallelFor parallel_for;
    MessageSink on_message; // only called on the thread that entered the library

    int effort = 3;                 // 1 (fast) to 5 (slow)
    unsigned max_order = 30;        // longest predictor written, 1 to 30
    bool strip_padding = false;     // also drop free/skip/wide boxes and CAF free chunks that hold no data
    bool verbose = false;
};

struct Stats {
    ContainerFormat format = ContainerFormat::unknown;
    uint64_t input_bytes = 0;
    uint64_t output_bytes = 0;
    uint64_t alac_tracks = 0;
    uint64_t packets_total = 0;
    uint64_t packets_shrunk = 0;
    uint64_t packets_skipped = 0; // not handled, kept verbatim
    uint64_t packet_bytes_in = 0;
    uint64_t packet_bytes_out = 0;
    uint64_t padding_saved_bytes = 0;
};

struct PacketResult {
    bool parsed = false; // false: packet not handled, data is a verbatim copy
    bool shrunk = false;
    std::vector<uint8_t> data;
};

ContainerFormat detect_format(const std::filesystem::path& path);

// Works on one packet. The cookie is the 24-byte ALACSpecificConfig (as in Matroska CodecPrivate),
// optionally followed by a channel layout or wrapped in 'frma'/'alac' atoms.
PacketResult pack_packet(const uint8_t* cookie, std::size_t cookie_size,
                         const uint8_t* packet, std::size_t size, const Config& cfg = {});

// True when both packets decode to the same samples and channel elements.
bool verify_packet_equal(const uint8_t* cookie, std::size_t cookie_size,
                         const uint8_t* a, std::size_t a_size,
                         const uint8_t* b, std::size_t b_size);

// The output is only written when it is smaller; otherwise it is a plain copy of the input,
// and an in-place run leaves the file untouched.
bool pack_file(const std::filesystem::path& input, const std::filesystem::path& output,
               const Config& cfg = {}, Stats* out_stats = nullptr);

bool verify_equal(const std::filesystem::path& a, const std::filesystem::path& b,
                  const Config& cfg = {});

} // namespace alacout

#endif // ALACOUT_HPP
