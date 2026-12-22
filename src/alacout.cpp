#include "alacout.hpp"

#include "alac_codec.hpp"
#include "caf.hpp"
#include "container.hpp"
#include "container_io.hpp"
#include "isobmff.hpp"
#include "messages.hpp"
#include "packet.hpp"
#include "temp_file.hpp"

#include <atomic>
#include <cstring>
#include <string>
#include <utility>

namespace alacout {

namespace {

using container::Bytes;
using container::View;

struct Counters {
    std::atomic<uint64_t> total{0};
    std::atomic<uint64_t> shrunk{0};
    std::atomic<uint64_t> skipped{0};
    std::atomic<uint64_t> bytes_in{0};
    std::atomic<uint64_t> bytes_out{0};
};

// finds the 'alac' configuration in a sample entry: a direct child in MP4, inside 'wave' in QuickTime
bool find_config(const uint8_t* data, std::size_t size, bool inside_wave, Bytes& config) {
    std::size_t at = 0;
    while (size - at >= 8u) {
        const uint8_t* p = data + at;
        const std::size_t len = detail::read_be32(p);
        if (len < 8u || len > size - at) return false;
        const auto is = [&](const char* tag) { return std::memcmp(p + 4, tag, 4) == 0; };
        if (is("alac") && len >= 12u + 24u) {
            detail::Cookie ck;
            if (!detail::parse_cookie(p + 12, len - 12u, ck)) return false;
            config.assign(p + 12, p + len);
            return true;
        }
        if (!inside_wave && is("wave")) return find_config(p + 8, len - 8u, true, config);
        at += len;
    }
    return false;
}

bool probe_sample_entry(View entry, Bytes& config) {
    if (entry.size < 36u || std::memcmp(entry.data + 4, "alac", 4) != 0) return false;
    // sound description header: 36 bytes, plus 16 in QuickTime v1 and 36 in v2
    const unsigned version = detail::read_be16(entry.data + 16);
    const std::size_t header = version == 0u ? 36u : (version == 1u ? 52u : (version == 2u ? 72u : 0u));
    if (header == 0u || header > entry.size) return false;
    return find_config(entry.data + header, entry.size - header, false, config);
}

bool probe_caf(View desc_and_cookie, Bytes& config) {
    const uint8_t* p = desc_and_cookie.data;
    detail::Cookie ck;
    if (desc_and_cookie.size <= 32u || std::memcmp(p + 8, "alac", 4) != 0) return false;
    if (!detail::parse_cookie(p + 32, desc_and_cookie.size - 32u, ck)) return false;
    config.assign(p + 32, p + desc_and_cookie.size);
    return true;
}

container::SampleCodec make_codec(ContainerFormat format, const Config& cfg, Counters* count) {
    container::SampleCodec codec;
    codec.probe = format == ContainerFormat::caf ? probe_caf : probe_sample_entry;
    const detail::SearchParams sp = detail::search_params(cfg.effort, cfg.max_order);
    codec.repack = [sp, count](const Bytes& config, std::size_t n, const View* in, Bytes* out) {
        detail::Cookie ck;
        if (!detail::parse_cookie(config.data(), config.size(), ck)) return;
        detail::SearchScratch scratch;
        for (std::size_t i = 0; i < n; ++i) {
            PacketResult r = detail::pack_one(ck, in[i].data, in[i].size, sp, scratch);
            count->total += 1u;
            count->shrunk += r.shrunk ? 1u : 0u;
            count->skipped += r.parsed ? 0u : 1u;
            count->bytes_in += in[i].size;
            count->bytes_out += r.data.size();
            if (r.shrunk) out[i] = std::move(r.data);
        }
    };
    codec.equal = [](const Bytes& config, View a, View b) {
        detail::Cookie ck;
        return detail::parse_cookie(config.data(), config.size(), ck) &&
               detail::same_audio(ck, a.data, a.size, b.data, b.size);
    };
    return codec;
}

container::Parallel make_parallel(const Config& cfg) {
    return [&cfg](std::size_t n, const std::function<void(std::size_t)>& body) { detail::run_parallel(n, cfg, body); };
}

} // namespace

ContainerFormat detect_format(const std::filesystem::path& path) {
    if (isobmff::is_isobmff_file(path)) return ContainerFormat::isobmff;
    if (caf::is_caf_file(path)) return ContainerFormat::caf;
    return ContainerFormat::unknown;
}

bool pack_file(const std::filesystem::path& input, const std::filesystem::path& output, const Config& cfg,
               Stats* out_stats) {
    detail::Messages msg(cfg.on_message, cfg.verbose);
    const std::string name = input.u8string();
    Stats st;
    st.format = detect_format(input);
    if (st.format == ContainerFormat::unknown) {
        msg.report(MessageLevel::warning, "not an MP4/M4A/MOV or CAF file: " + name);
        if (out_stats) *out_stats = st;
        return false;
    }

    Counters count;
    const container::SampleCodec codec = make_codec(st.format, cfg, &count);
    container::Options opt;
    opt.strip_padding = cfg.strip_padding;
    const container::Parallel parallel = make_parallel(cfg);
    const auto pack = st.format == ContainerFormat::caf ? caf::pack : isobmff::pack;
    container::Report rep = pack(input, output, codec, opt, parallel);

    bool ok = rep.outcome == container::Outcome::written;
    if (rep.outcome == container::Outcome::unchanged) {
        if (rep.tracks == 0) msg.report(MessageLevel::warning, "no ALAC track to work on: " + name);
        ok = detail::copy_file_atomic(input, output, rep.error);
        if (!ok) rep.outcome = container::Outcome::failed;
    }
    if (!ok) {
        const bool refused = rep.outcome == container::Outcome::refused;
        msg.report(refused ? MessageLevel::warning : MessageLevel::error,
                   rep.error + (refused ? ", left untouched: " : ": ") + name);
    }
    msg.flush();

    st.input_bytes = rep.input_bytes;
    st.output_bytes = rep.output_bytes;
    st.alac_tracks = rep.tracks;
    st.padding_saved_bytes = rep.padding_bytes;
    st.packets_total = count.total;
    st.packets_shrunk = count.shrunk;
    st.packets_skipped = count.skipped;
    st.packet_bytes_in = count.bytes_in;
    st.packet_bytes_out = count.bytes_out;
    if (out_stats) *out_stats = st;
    return ok;
}

bool verify_equal(const std::filesystem::path& a, const std::filesystem::path& b, const Config& cfg) {
    const ContainerFormat fa = detect_format(a);
    if (fa == ContainerFormat::unknown || fa != detect_format(b)) return false;
    if (container::same_bytes(a, b)) return true;
    const auto equal = fa == ContainerFormat::caf ? caf::equal : isobmff::equal;
    return equal(a, b, make_codec(fa, cfg, nullptr), {}, make_parallel(cfg));
}

} // namespace alacout
