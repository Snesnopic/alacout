#include "alacout.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

std::filesystem::path fuzz_dir() {
#ifdef _WIN32
    const auto pid = static_cast<long long>(_getpid());
#else
    const auto pid = static_cast<long long>(getpid());
#endif
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("alacout_fuzz_" + std::to_string(pid));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void require(bool ok) {
    if (!ok) std::abort();
}

// input: marker byte, effort byte, 24-byte cookie, packet
void fuzz_packet(const uint8_t* data, std::size_t size, alacout::Config cfg) {
    if (size < 26u) return;
    // the slow levels only on short packets, or most of the time goes into a few inputs
    cfg.effort = 1 + data[1] % (size < 1500u ? 5 : 2);
    cfg.max_order = 1u + data[1] / 8u;
    std::vector<uint8_t> cookie(data + 2, data + 26);
    // bounds the time spent per packet, not the values the parser sees
    cookie[0] = cookie[1] = 0;
    cookie[2] = static_cast<uint8_t>(cookie[2] & 0x1Fu);
    const uint8_t* packet = data + 26;
    const std::size_t n = size - 26u;
    const auto r = alacout::pack_packet(cookie.data(), cookie.size(), packet, n, cfg);
    require(r.data.size() <= n && r.shrunk == (r.data.size() < n));
    require(r.parsed || (!r.shrunk && std::equal(r.data.begin(), r.data.end(), packet)));
    require(alacout::verify_packet_equal(cookie.data(), cookie.size(), packet, n, r.data.data(), r.data.size()));
    const auto again = alacout::pack_packet(cookie.data(), cookie.size(), r.data.data(), r.data.size(), cfg);
    require(again.parsed == r.parsed && again.data.size() <= r.data.size());
    require(alacout::verify_packet_equal(cookie.data(), cookie.size(), packet, n, again.data.data(), again.data.size()));
}

void fuzz_file(const uint8_t* data, std::size_t size, alacout::Config cfg) {
    static const std::filesystem::path kDir = fuzz_dir();
    const std::filesystem::path in = kDir / "in.bin";
    const std::filesystem::path out = kDir / "out.bin";
    {
        std::ofstream o(in, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    cfg.strip_padding = size % 2u != 0;
    alacout::Stats st;
    std::error_code ec;
    if (alacout::pack_file(in, out, cfg, &st)) {
        const auto written = std::filesystem::file_size(out, ec);
        require(!ec && written <= size && written == st.output_bytes);
        require(alacout::verify_equal(in, out, cfg));
        require(alacout::pack_file(out, out, cfg) && std::filesystem::file_size(out, ec) <= written);
    } else {
        require(!std::filesystem::exists(out));
    }
    std::filesystem::remove(out, ec);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, std::size_t size) {
    if (size < 8u || size > (1u << 18u)) return 0;
    alacout::Config cfg;
    cfg.max_threads = 1;
    cfg.effort = 1;
    cfg.on_message = [](alacout::MessageLevel, std::string_view) {};
    if (data[0] == 'P') fuzz_packet(data, size, cfg);
    else fuzz_file(data, size, cfg);
    return 0;
}
