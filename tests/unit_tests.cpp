#include "alac_codec.hpp"
#include "alacout.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <sys/xattr.h>
#endif

namespace fs = std::filesystem;
using namespace alacout;
using namespace alacout::detail;
using Data = std::vector<uint8_t>;

namespace {

int g_failures = 0;

void expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        g_failures++;
    }
}

#define EXPECT(x) expect((x), #x, __LINE__)

constexpr uint32_t kFrame = 1024;

struct Rng {
    uint32_t s;
    uint32_t next() {
        s ^= s << 13u;
        s ^= s >> 17u;
        s ^= s << 5u;
        return s;
    }
};

void append(Data& dst, const Data& src) { dst.insert(dst.end(), src.begin(), src.end()); }

void put32(Data& d, uint32_t v) {
    uint8_t b[4];
    write_be32(b, v);
    d.insert(d.end(), b, b + 4);
}

void put64(Data& d, uint64_t v) {
    put32(d, static_cast<uint32_t>(v >> 32u));
    put32(d, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

Data make_cookie(unsigned depth, unsigned channels, uint32_t frame = kFrame) {
    Data d;
    put32(d, frame);
    for (unsigned v : {0u, depth, 40u, 10u, 14u, channels, 0u, 255u}) d.push_back(static_cast<uint8_t>(v));
    put32(d, 0);
    put32(d, 0);
    put32(d, 44100);
    return d;
}

Cookie parsed(const Data& cookie) {
    Cookie ck;
    EXPECT(parse_cookie(cookie.data(), cookie.size(), ck));
    return ck;
}

std::vector<int32_t> tone(unsigned depth, std::size_t n, uint32_t seed) {
    Rng rng{seed * 2654435761u + 1u};
    const double full = std::ldexp(1.0, static_cast<int>(depth) - 1);
    const double f = 0.01 + 0.003 * (seed % 17u);
    std::vector<int32_t> x(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i);
        const double noise = static_cast<double>(rng.next() % 2001u) / 1000.0 - 1.0;
        const double v = full * (0.3 * std::sin(f * t) + 0.1 * std::sin(5.3 * f * t) + 0.0005 * noise);
        x[i] = static_cast<int32_t>(v);
    }
    return x;
}

// what a weak encoder would write: no stereo matrix, four coefficients starting from zero
Data make_packet(const Data& cookie, const std::vector<unsigned>& tags, uint32_t samples, uint32_t seed,
                 bool escape = false, unsigned shift = 0) {
    const Cookie ck = parsed(cookie);
    Packet pk;
    pk.samples = samples;
    std::vector<ElementParams> params;
    std::array<unsigned, 8> used{};
    for (unsigned tag : tags) {
        Element e;
        e.params.tag = tag;
        e.params.instance = used[tag]++;
        e.params.escape = escape;
        e.params.shift_bytes = escape ? 0u : shift;
        for (unsigned c = 0; c < e.params.channels(); ++c) {
            e.pcm[c] = tone(ck.bit_depth, samples, seed + c);
            e.params.ch[c].order = 4;
        }
        params.push_back(e.params);
        pk.elements.push_back(std::move(e));
    }
    Data out;
    EXPECT(encode_packet(ck, pk, params, out));
    return out;
}

Data make_box(const char (&tag)[5], const Data& payload, bool largesize = false) {
    Data b;
    put32(b, largesize ? 1u : static_cast<uint32_t>(payload.size() + 8u));
    b.insert(b.end(), tag, tag + 4);
    if (largesize) put64(b, payload.size() + 16u);
    append(b, payload);
    return b;
}

Data full_box(const char (&tag)[5], uint32_t vf, const Data& payload) {
    Data p;
    put32(p, vf);
    append(p, payload);
    return make_box(tag, p);
}

struct Mp4Opts {
    bool co64 = false;
    bool large_mdat = false;
    bool moov_first = false;
    bool wave = false;
    bool encrypted = false;
    bool external_dref = false;
    bool hint = false;
    bool moof = false;
    bool iloc_top = false;
    bool iloc_moov = false;
    bool iloc_udta = false;
    bool other_track = false;
    bool uniform = false;
};

Data make_iloc_meta() { return full_box("meta", 0, full_box("iloc", 0, Data(14, 0))); }

Data make_track(const char (&handler)[5], const Data& entry, const std::vector<uint32_t>& sizes, uint32_t per_chunk,
                const std::vector<uint64_t>& offsets, bool co64, bool external, bool uniform = false) {
    Data stsd;
    put32(stsd, 1);
    append(stsd, entry);
    Data stsz;
    put32(stsz, uniform ? sizes[0] : 0u);
    put32(stsz, static_cast<uint32_t>(sizes.size()));
    if (!uniform) {
        for (uint32_t s : sizes) put32(stsz, s);
    }
    Data stsc;
    const auto rest = static_cast<uint32_t>(sizes.size() % per_chunk);
    put32(stsc, rest ? 2u : 1u);
    for (uint32_t v : {1u, per_chunk, 1u}) put32(stsc, v);
    if (rest) {
        for (uint32_t v : {static_cast<uint32_t>(offsets.size()), rest, 1u}) put32(stsc, v);
    }
    Data stco;
    put32(stco, static_cast<uint32_t>(offsets.size()));
    for (uint64_t o : offsets) {
        if (co64) put64(stco, o);
        else put32(stco, static_cast<uint32_t>(o));
    }
    Data stbl = full_box("stsd", 0, stsd);
    append(stbl, full_box("stsz", 0, stsz));
    append(stbl, full_box("stsc", 0, stsc));
    append(stbl, co64 ? full_box("co64", 0, stco) : full_box("stco", 0, stco));
    Data dref;
    put32(dref, 1);
    append(dref, full_box("url ", external ? 0u : 1u, external ? Data{'x', '.', 'm', 'o', 'v', 0} : Data{}));
    Data minf = make_box("dinf", full_box("dref", 0, dref));
    append(minf, make_box("stbl", stbl));
    Data hdlr(20, 0);
    std::memcpy(hdlr.data() + 4, handler, 4);
    Data mdia = full_box("hdlr", 0, hdlr);
    append(mdia, make_box("minf", minf));
    return make_box("trak", make_box("mdia", mdia));
}

Data make_entry(const Data& cookie, const Mp4Opts& o) {
    Data e(28, 0);
    e[7] = 1;
    e[17] = 2;
    e[19] = 16;
    const Data config = full_box("alac", 0, cookie);
    if (o.wave) {
        e[9] = 1; // quicktime v1
        e.insert(e.end(), 16, 0);
        Data wave = make_box("frma", {'a', 'l', 'a', 'c'});
        append(wave, config);
        append(wave, make_box("\0\0\0\0", {}));
        append(e, make_box("wave", wave));
    } else {
        append(e, config);
    }
    return o.encrypted ? make_box("enca", e) : make_box("alac", e);
}

// two samples per chunk, 7 stray bytes between chunks, optional text track in between
Data make_mp4(const Data& cookie, const std::vector<Data>& packets, const Mp4Opts& o) {
    const Data ftyp = make_box("ftyp", {'M', '4', 'A', ' ', 0, 0, 0, 0});
    const auto build_moov = [&](const std::vector<uint64_t>& at, const std::vector<uint64_t>& text_at) {
        std::vector<uint32_t> sizes;
        sizes.reserve(packets.size());
        for (const Data& p : packets) sizes.push_back(static_cast<uint32_t>(p.size()));
        Data moov = full_box("mvhd", 0, Data(96, 0));
        append(moov, make_track("soun", make_entry(cookie, o), sizes, 2, at, o.co64, o.external_dref, o.uniform));
        if (o.other_track) {
            append(moov, make_track("text", make_box("text", Data(8, 0)), std::vector<uint32_t>(text_at.size(), 5),
                                    1, text_at, false, false));
        }
        if (o.hint) append(moov, make_track("hint", make_box("rtp ", Data(16, 0)), {}, 1, {}, false, false));
        Data udta = make_box("name", {'C', 'H', 'I', 'S', 'E', 'L'});
        if (o.iloc_udta) {
            append(udta, make_iloc_meta());
            put32(udta, 0); // quicktime terminator
        }
        append(moov, make_box("udta", udta));
        append(moov, make_box("free", Data(64, 0)));
        if (o.iloc_moov) append(moov, make_iloc_meta());
        return make_box("moov", moov);
    };
    const std::size_t chunks = (packets.size() + 1u) / 2u;
    const std::size_t moov_size = build_moov(std::vector<uint64_t>(chunks), std::vector<uint64_t>(chunks)).size();
    const uint64_t base = ftyp.size() + (o.moov_first ? moov_size : 0u) + (o.large_mdat ? 16u : 8u);
    Data mdat;
    std::vector<uint64_t> at;
    std::vector<uint64_t> text_at;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        if (i % 2u == 0) {
            text_at.push_back(base + mdat.size());
            append(mdat, {'s', 't', 'r', 'a', 'y', '!', '!'});
            at.push_back(base + mdat.size());
        }
        append(mdat, packets[i]);
    }
    Data file = ftyp;
    if (o.moov_first) append(file, build_moov(at, text_at));
    append(file, make_box("mdat", mdat, o.large_mdat));
    if (!o.moov_first) append(file, build_moov(at, text_at));
    if (o.moof) append(file, make_box("moof", Data(8, 0)));
    if (o.iloc_top) append(file, make_iloc_meta());
    return file;
}

Data caf_chunk(const char (&tag)[5], const Data& payload, bool open_ended = false) {
    Data c(tag, tag + 4);
    put64(c, open_ended ? ~0ULL : payload.size());
    append(c, payload);
    return c;
}

Data make_caf(const Data& cookie, const std::vector<Data>& packets, bool data_last, bool open_ended = false,
              const char (&codec)[5] = "alac") {
    Data file = {'c', 'a', 'f', 'f', 0, 1, 0, 0};
    Data desc;
    put64(desc, 0x40E5888000000000ULL);
    desc.insert(desc.end(), codec, codec + 4);
    for (uint32_t v : {1u, 0u, kFrame, 2u, 0u}) put32(desc, v);
    append(file, caf_chunk("desc", desc));
    append(file, caf_chunk("kuki", cookie));
    append(file, caf_chunk("free", Data(50, 0)));
    Data pakt;
    put64(pakt, packets.size());
    put64(pakt, packets.size() * kFrame);
    put64(pakt, 0);
    Data body(4, 0);
    for (const Data& p : packets) {
        const auto n = static_cast<uint32_t>(p.size());
        if (n >= (1u << 14u)) pakt.push_back(static_cast<uint8_t>(0x80u | (n >> 14u)));
        if (n >= (1u << 7u)) pakt.push_back(static_cast<uint8_t>(0x80u | ((n >> 7u) & 0x7Fu)));
        pakt.push_back(static_cast<uint8_t>(n & 0x7Fu));
        append(body, p);
    }
    if (!data_last) append(file, caf_chunk("data", body));
    append(file, caf_chunk("pakt", pakt));
    append(file, caf_chunk("info", {0, 0, 0, 1, 'C', 'H', 'I', 'S', 'E', 'L', 0, 'x', 0}));
    if (data_last) append(file, caf_chunk("data", body, open_ended));
    return file;
}

void write_file(const fs::path& p, const Data& v) {
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size()));
}

Data read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* name) : path(fs::temp_directory_path() / fs::u8path(name)) {
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

Config quiet() {
    Config cfg;
    cfg.max_threads = 2;
    cfg.effort = 1;
    cfg.on_message = [](MessageLevel, std::string_view) {};
    return cfg;
}

std::vector<Data> stereo_packets(const Data& cookie, unsigned count, uint32_t seed = 1) {
    std::vector<Data> v;
    v.reserve(count);
    for (unsigned i = 0; i < count; ++i) v.push_back(make_packet(cookie, {1}, i + 1u == count ? 300u : kFrame, seed + i));
    return v;
}

std::size_t find_text(const Data& d, const char* text) {
    const std::size_t n = std::strlen(text);
    return static_cast<std::size_t>(std::search(d.begin(), d.end(), text, text + n) - d.begin());
}

void test_bitstream() {
    BitWriter bw;
    Rng rng{99};
    std::vector<std::pair<uint32_t, unsigned>> items;
    for (int i = 0; i < 5000; ++i) {
        const unsigned n = 1u + rng.next() % 32u;
        const uint32_t v = n == 32u ? rng.next() : rng.next() & ((1u << n) - 1u);
        items.emplace_back(v, n);
        bw.write(v, n);
    }
    const std::size_t bits = bw.bits();
    Data d = bw.finish();
    EXPECT(d.size() == (bits + 7u) / 8u);
    const std::size_t size = d.size();
    d.resize(size + BitReader::kPad);
    BitReader br(d.data(), size);
    bool same = true;
    for (const auto& [v, n] : items) same = same && br.read(n) == v;
    EXPECT(same && br.pos() == bits && !br.overrun());
    br.skip(64);
    EXPECT(br.overrun() && br.left() == 0 && br.peek() == 0);
    EXPECT(sign_extend(0x8u, 4) == -8 && sign_extend(0x7u, 4) == 7 && sign_extend(0xFFFFFFFFu, 32) == -1);
    EXPECT(lead_zeros(0) == 32 && lead_zeros(1) == 31 && lead_zeros(0x80000000u) == 0);
}

void test_cookie_forms() {
    const Data raw = make_cookie(16, 2);
    const Data pkt = make_packet(raw, {1}, kFrame, 3);
    Data layout = raw;
    append(layout, Data(24, 0));
    Data wrapped = make_box("frma", {'a', 'l', 'a', 'c'});
    append(wrapped, full_box("alac", 0, raw));
    for (const Data& ck : {raw, layout, full_box("alac", 0, raw), wrapped}) {
        const PacketResult r = pack_packet(ck.data(), ck.size(), pkt.data(), pkt.size(), quiet());
        EXPECT(r.parsed && r.shrunk && r.data.size() < pkt.size());
        EXPECT(verify_packet_equal(ck.data(), ck.size(), pkt.data(), pkt.size(), r.data.data(), r.data.size()));
    }
    for (std::size_t n = 0; n < raw.size(); ++n) {
        Cookie ck;
        EXPECT(!parse_cookie(raw.data(), n, ck));
    }
    Data bad = raw;
    bad[5] = 17; // no such depth
    const PacketResult r = pack_packet(bad.data(), bad.size(), pkt.data(), pkt.size(), quiet());
    EXPECT(!r.parsed && !r.shrunk && r.data == pkt);
}

void test_packet_layouts() {
    struct Case {
        unsigned depth;
        std::vector<unsigned> tags;
        unsigned channels;
        uint32_t samples;
        bool escape;
        unsigned shift;
    };
    const std::vector<Case> cases = {
        {16, {1}, 2, kFrame, false, 0},       {16, {0}, 1, kFrame, false, 0},
        {16, {1}, 2, 1, false, 0},            {16, {1}, 2, 3, false, 0},
        {16, {1}, 2, 17, false, 0},           {16, {1}, 2, kFrame, true, 0},
        {20, {1}, 2, kFrame, false, 0},       {20, {0}, 1, 500, true, 0},
        {24, {1}, 2, kFrame, false, 1},       {24, {1}, 2, kFrame, false, 0},
        {24, {0}, 1, kFrame, false, 2},       {32, {1}, 2, kFrame, false, 2},
        {32, {0}, 1, kFrame, false, 1},       {32, {1}, 2, 77, true, 0},
        {16, {0, 1, 1, 3}, 6, kFrame, false, 0}, {24, {0, 1, 1, 1, 3}, 8, kFrame, false, 1},
        {16, {0, 1, 0}, 4, kFrame, false, 0},
    };
    for (const Case& c : cases) {
        const Data cookie = make_cookie(c.depth, c.channels);
        const Cookie ck = parsed(cookie);
        const Data pkt = make_packet(cookie, c.tags, c.samples, 7, c.escape, c.shift);
        Packet pk;
        EXPECT(decode_packet(ck, pkt.data(), pkt.size(), pk) == DecodeStatus::ok);
        EXPECT(pk.samples == c.samples && pk.elements.size() == c.tags.size());
        EXPECT((pk.used_bits + 7u) / 8u == pkt.size());
        for (std::size_t i = 0; i < pk.elements.size(); ++i) {
            EXPECT(pk.elements[i].pcm[0] == tone(c.depth, c.samples, 7));
            if (c.tags[i] == 1u) EXPECT(pk.elements[i].pcm[1] == tone(c.depth, c.samples, 8));
        }
        for (int effort : {1, 3, 5}) {
            Config cfg = quiet();
            cfg.effort = effort;
            const PacketResult r = pack_packet(cookie.data(), cookie.size(), pkt.data(), pkt.size(), cfg);
            EXPECT(r.parsed && r.data.size() <= pkt.size());
            EXPECT(c.samples < kFrame || r.shrunk);
            EXPECT(verify_packet_equal(cookie.data(), cookie.size(), pkt.data(), pkt.size(), r.data.data(), r.data.size()));
            const PacketResult again = pack_packet(cookie.data(), cookie.size(), r.data.data(), r.data.size(), cfg);
            EXPECT(again.data.size() <= r.data.size());
        }
        Data flipped = pkt;
        flipped[pkt.size() / 2u] ^= 0x10u;
        // in a tiny packet that bit belongs to a coefficient no sample uses
        EXPECT(c.samples < 5u ||
               !verify_packet_equal(cookie.data(), cookie.size(), pkt.data(), pkt.size(), flipped.data(), flipped.size()));
        // extra zero bytes are dropped
        Data padded = pkt;
        padded.insert(padded.end(), 9, 0);
        const PacketResult r = pack_packet(cookie.data(), cookie.size(), padded.data(), padded.size(), quiet());
        EXPECT(r.shrunk && r.data.size() <= pkt.size());
    }
}

void test_max_order() {
    const Data cookie = make_cookie(16, 2);
    const Cookie ck = parsed(cookie);
    const Data pkt = make_packet(cookie, {1}, kFrame, 21);
    std::size_t last = pkt.size();
    for (unsigned limit : {1u, 4u, 8u, 30u}) {
        Config cfg = quiet();
        cfg.effort = 3;
        cfg.max_order = limit;
        const PacketResult r = pack_packet(cookie.data(), cookie.size(), pkt.data(), pkt.size(), cfg);
        Packet pk;
        EXPECT(decode_packet(ck, r.data.data(), r.data.size(), pk) == DecodeStatus::ok);
        if (r.shrunk && pk.elements.size() == 1u) {
            for (const Predictor& p : pk.elements[0].params.ch) EXPECT(p.order <= std::max(limit, 4u) || p.order == kDeltaOrder);
        }
        EXPECT(r.data.size() <= last);
        last = r.data.size();
    }
}

void test_silence_and_noise() {
    const Data cookie = make_cookie(16, 2);
    const Cookie ck = parsed(cookie);
    for (bool noise : {false, true}) {
        Rng rng{5};
        Packet pk;
        pk.samples = kFrame;
        pk.elements.resize(1);
        Element& e = pk.elements[0];
        e.params.tag = 1;
        for (auto& ch : e.pcm) {
            for (uint32_t i = 0; i < kFrame; ++i) ch.push_back(noise ? static_cast<int16_t>(rng.next() & 0xFFFFu) : 0);
        }
        for (auto& p : e.params.ch) p.order = 4;
        Data coded;
        EXPECT(encode_packet(ck, pk, {e.params}, coded));
        for (int effort = 1; effort <= 5; ++effort) {
            Config cfg = quiet();
            cfg.effort = effort;
            const PacketResult r = pack_packet(cookie.data(), cookie.size(), coded.data(), coded.size(), cfg);
            EXPECT(r.shrunk);
            EXPECT(verify_packet_equal(cookie.data(), cookie.size(), coded.data(), coded.size(), r.data.data(), r.data.size()));
        }
    }
}

void test_exact_cost() {
    const Cookie ck = parsed(make_cookie(16, 2));
    Rng rng{17};
    for (unsigned pb = 0; pb < 8u; ++pb) {
        std::vector<int32_t> res(kFrame);
        for (std::size_t i = 0; i < res.size(); ++i) {
            const uint32_t span = i % 300u < 100u ? 1u : (i % 300u < 200u ? 40u : 60000u);
            res[i] = static_cast<int32_t>(rng.next() % span) - static_cast<int32_t>(span / 2u);
        }
        BitWriter bw;
        write_residual(bw, ck, res.data(), res.size(), pb, 17);
        const uint64_t cost = residual_bits(ck, res.data(), res.size(), pb, 17);
        EXPECT(cost == bw.bits());
        ResidualCost inc(ck, pb, 17);
        for (std::size_t at = 0; at < res.size(); at += 37u) inc.add(res.data() + at, std::min<std::size_t>(37u, res.size() - at));
        EXPECT(inc.finish() == cost);
        EXPECT(residual_bits(ck, res.data(), res.size(), pb, 17, 100) >= 100);
    }
}

void test_unsafe_predictors_are_refused() {
    std::vector<int32_t> x(200);
    std::vector<int32_t> res(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) x[i] = (i / 7u) % 2u ? 32767 : -32768;
    Predictor p;
    p.order = 8;
    p.den = 9;
    p.coef.fill(0);
    EXPECT(predict_strict(x.data(), res.data(), x.size(), p, 17));
    p.coef.fill(30000); // the sum leaves int32
    EXPECT(!predict_strict(x.data(), res.data(), x.size(), p, 17));

    p.coef.fill(0);
    p.coef[7] = 32767; // the first upward step leaves int16
    p.coef[6] = -32768;
    EXPECT(!predict_strict(x.data(), res.data(), x.size(), p, 17));

    const Data cookie = make_cookie(16, 1);
    Packet pk;
    pk.samples = static_cast<uint32_t>(x.size());
    pk.elements.resize(1);
    pk.elements[0].pcm[0] = x;
    ElementParams ep;
    ep.ch[0] = p;
    Data out;
    EXPECT(!encode_packet(parsed(cookie), pk, {ep}, out));
}

void test_corrupt_packets() {
    Rng rng{1234};
    for (unsigned depth : {16u, 24u, 32u}) {
        const Data cookie = make_cookie(depth, 2);
        const Data pkt = make_packet(cookie, {1}, 256, 5, false, depth == 16u ? 0u : 1u);
        for (std::size_t n = 0; n < pkt.size(); n += 1u + n / 40u) {
            const PacketResult r = pack_packet(cookie.data(), cookie.size(), pkt.data(), n, quiet());
            EXPECT(!r.parsed && r.data == Data(pkt.begin(), pkt.begin() + static_cast<std::ptrdiff_t>(n)));
        }
        for (int i = 0; i < 400; ++i) {
            Data bad = pkt;
            for (uint32_t k = 0; k <= rng.next() % 3u; ++k) {
                bad[rng.next() % (i % 2 ? bad.size() : 20u)] ^= static_cast<uint8_t>(1u << (rng.next() % 8u));
            }
            const PacketResult r = pack_packet(cookie.data(), cookie.size(), bad.data(), bad.size(), quiet());
            EXPECT(r.data.size() <= bad.size());
            EXPECT(verify_packet_equal(cookie.data(), cookie.size(), bad.data(), bad.size(), r.data.data(), r.data.size()));
        }
    }
}

void test_isobmff_layouts() {
    const TempDir dir("alacout_ut_mp4");
    const Data cookie = make_cookie(16, 2);
    const std::vector<Data> packets = stereo_packets(cookie, 7);
    std::vector<Mp4Opts> layouts(6);
    layouts[1].co64 = true;
    layouts[2].large_mdat = true;
    layouts[3].moov_first = true;
    layouts[4].wave = true;
    layouts[5].other_track = layouts[5].moov_first = layouts[5].co64 = layouts[5].large_mdat = true;
    for (const Mp4Opts& o : layouts) {
        const fs::path in = dir.path / "in.m4a";
        const fs::path out = dir.path / "out.m4a";
        const Data src = make_mp4(cookie, packets, o);
        write_file(in, src);
        Stats st;
        EXPECT(pack_file(in, out, quiet(), &st));
        EXPECT(st.format == ContainerFormat::isobmff && st.alac_tracks == 1 && st.packets_total == 7);
        EXPECT(st.packets_shrunk == 7 && st.output_bytes == fs::file_size(out) && st.input_bytes == src.size());
        EXPECT(st.input_bytes - st.output_bytes == st.packet_bytes_in - st.packet_bytes_out);
        EXPECT(verify_equal(in, out, quiet()));
        const Data good = read_file(out);
        EXPECT(find_text(good, "CHISEL") < good.size());
        if (good.empty()) continue;
        // chunk offsets still point right behind the stray bytes
        const std::size_t table = find_text(good, o.co64 ? "co64" : "stco") + 12u;
        const uint64_t first = o.co64 ? read_be64(good.data() + table) : read_be32(good.data() + table);
        EXPECT(first > 7u && std::memcmp(good.data() + first - 7u, "stray!!", 7) == 0);

        // any change outside the packets is noticed
        for (const char* mark : {"CHISEL", "stray!!", "mvhd", "M4A "}) {
            Data bad = good;
            const std::size_t at = find_text(bad, mark);
            EXPECT(at < bad.size());
            bad[at + 4u] ^= 0x01u;
            write_file(dir.path / "bad.m4a", bad);
            EXPECT(!verify_equal(in, dir.path / "bad.m4a", quiet()));
        }
        // and so is a packet swapped for another valid one
        std::vector<Data> other = packets;
        other[3] = make_packet(cookie, {1}, kFrame, 77);
        write_file(dir.path / "bad.m4a", make_mp4(cookie, other, o));
        EXPECT(!verify_equal(in, dir.path / "bad.m4a", quiet()));

        Config strip = quiet();
        strip.strip_padding = true;
        EXPECT(pack_file(in, dir.path / "strip.m4a", strip, &st));
        EXPECT(st.padding_saved_bytes == 72 && fs::file_size(dir.path / "strip.m4a") == good.size() - 72u);
        EXPECT(verify_equal(in, dir.path / "strip.m4a", quiet()));

        // in place, twice: the second run finds nothing or gets smaller
        EXPECT(pack_file(in, in, quiet()));
        EXPECT(read_file(in) == good);
        EXPECT(pack_file(in, in, quiet()));
        EXPECT(fs::file_size(in) <= good.size());
    }
}

void test_uniform_sample_size() {
    const TempDir dir("alacout_ut_uniform");
    const Data cookie = make_cookie(16, 2);
    const fs::path in = dir.path / "in.m4a";
    const fs::path out = dir.path / "out.m4a";
    Mp4Opts o;
    o.uniform = true;
    const Data a = make_packet(cookie, {1}, kFrame, 9);
    Data b = make_packet(cookie, {1}, kFrame, 10);
    Data padded = a;
    padded.resize(std::max(a.size(), b.size()) + 1u);
    b.resize(padded.size());
    // equal results fit the single size field, different ones leave the file alone
    const std::vector<std::vector<Data>> tracks = {{a}, {a, a, a}, {padded, b}};
    for (const auto& packets : tracks) {
        const Data src = make_mp4(cookie, packets, o);
        write_file(in, src);
        EXPECT(pack_file(in, out, quiet()));
        EXPECT(verify_equal(in, out, quiet()));
        if (packets.size() == 2u) EXPECT(read_file(out) == src);
        else EXPECT(fs::file_size(out) < src.size());
    }
}

void test_isobmff_refusals() {
    const TempDir dir("alacout_ut_refuse");
    const Data cookie = make_cookie(16, 2);
    const std::vector<Data> packets = stereo_packets(cookie, 4);
    std::vector<Mp4Opts> bad(7);
    bad[0].moof = true;
    bad[1].iloc_top = true;
    bad[2].iloc_moov = true;
    bad[3].iloc_udta = true;
    bad[4].hint = true;
    bad[5].encrypted = true;
    bad[6].external_dref = true;
    for (const Mp4Opts& o : bad) {
        const fs::path in = dir.path / "in.m4a";
        const fs::path out = dir.path / "out.m4a";
        const Data src = make_mp4(cookie, packets, o);
        write_file(in, src);
        int warnings = 0;
        Config cfg = quiet();
        cfg.on_message = [&](MessageLevel l, std::string_view) { warnings += l == MessageLevel::warning ? 1 : 0; };
        EXPECT(!pack_file(in, out, cfg));
        EXPECT(warnings == 1 && !fs::exists(out));
        EXPECT(!pack_file(in, in, cfg));
        EXPECT(read_file(in) == src);
        EXPECT(verify_equal(in, in));
    }
}

void test_caf() {
    const TempDir dir("alacout_ut_caf");
    const Data cookie = make_cookie(16, 2);
    const std::vector<Data> packets = stereo_packets(cookie, 5);
    const fs::path in = dir.path / "in.caf";
    const fs::path out = dir.path / "out.caf";
    for (int layout = 0; layout < 3; ++layout) {
        const Data src = make_caf(cookie, packets, layout > 0, layout == 2);
        write_file(in, src);
        Stats st;
        EXPECT(pack_file(in, out, quiet(), &st));
        EXPECT(st.format == ContainerFormat::caf && st.packets_shrunk == 5 && st.output_bytes == fs::file_size(out));
        EXPECT(st.output_bytes < st.input_bytes);
        EXPECT(verify_equal(in, out, quiet()));
        const Data good = read_file(out);
        for (const char* mark : {"CHISEL", "desc", "kuki"}) {
            Data bad = good;
            bad[find_text(bad, mark) + (mark[0] == 'C' ? 4u : 14u)] ^= 0x01u;
            write_file(dir.path / "bad.caf", bad);
            EXPECT(!verify_equal(in, dir.path / "bad.caf", quiet()));
        }
        Config strip = quiet();
        strip.strip_padding = true;
        EXPECT(pack_file(in, dir.path / "strip.caf", strip, &st));
        EXPECT(st.padding_saved_bytes == 62 && st.output_bytes == good.size() - 62u);
        EXPECT(verify_equal(in, dir.path / "strip.caf", quiet()));
        EXPECT(pack_file(out, out, quiet()));
        EXPECT(fs::file_size(out) <= good.size());

        // damaged tables are refused, the output is never created
        const std::size_t pakt = find_text(src, "pakt");
        for (std::size_t at : {pakt + 12u, pakt + 19u, pakt + 36u}) {
            Data bad = src;
            bad[at] ^= 0x7Fu;
            write_file(dir.path / "bad.caf", bad);
            EXPECT(!pack_file(dir.path / "bad.caf", dir.path / "none.caf", quiet()));
            EXPECT(!fs::exists(dir.path / "none.caf"));
        }
    }
    const Data foreign = make_caf(cookie, packets, true, false, "aac ");
    write_file(in, foreign);
    EXPECT(pack_file(in, out, quiet()));
    EXPECT(read_file(out) == foreign);
}

void test_corrupt_files() {
    const TempDir dir("alacout_ut_corrupt");
    const Data cookie = make_cookie(16, 2);
    const std::vector<Data> packets = stereo_packets(cookie, 3);
    Mp4Opts o;
    o.other_track = true;
    const fs::path in = dir.path / "in.bin";
    const fs::path out = dir.path / "out.bin";
    Rng rng{77};
    for (const Data& src : {make_mp4(cookie, packets, o), make_caf(cookie, packets, false)}) {
        const bool mp4 = src[0] == 0;
        const std::size_t header_at = mp4 ? find_text(src, "moov") : find_text(src, "pakt");
        for (int i = 0; i < 300; ++i) {
            Data bad = src;
            if (i < 60) {
                bad.resize(src.size() * static_cast<std::size_t>(i) / 60u);
            } else {
                const std::size_t span = i % 2 ? src.size() - header_at : 40u;
                const std::size_t from = i % 2 ? header_at : 0u;
                bad[from + rng.next() % span] = static_cast<uint8_t>(rng.next() & 0xFFu);
            }
            write_file(in, bad);
            std::error_code ec;
            fs::remove(out, ec);
            if (pack_file(in, out, quiet())) EXPECT(verify_equal(in, out, quiet()));
            else EXPECT(!fs::exists(out));
            EXPECT(read_file(in) == bad);
        }
    }
    EXPECT(!pack_file(dir.path / "missing.m4a", out, quiet()));
    std::size_t files = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) files += e.path() != in && e.path() != out ? 1u : 0u;
    EXPECT(files == 0);
}

void test_threads_and_messages() {
    const TempDir dir("alacout_ut_\xC3\xBCn\xC3\xAF\xE6\x97\xA5");
    const Data cookie = make_cookie(16, 2);
    const fs::path in = dir.path / fs::u8path("\xE9\x9F\xB3\xE6\xA5\xBD.m4a");
    write_file(in, make_mp4(cookie, stereo_packets(cookie, 40), {}));
    Data reference;
    for (unsigned t : {1u, 2u, 4u}) {
        Config cfg = quiet();
        cfg.max_threads = t;
        const fs::path out = dir.path / "out.m4a";
        EXPECT(pack_file(in, out, cfg));
        if (reference.empty()) reference = read_file(out);
        EXPECT(read_file(out) == reference);
    }
    Config cfg = quiet();
    std::atomic<int> calls{0};
    cfg.parallel_for = [&](std::size_t n, const std::function<void(std::size_t)>& body) {
        calls++;
        std::thread a([&] { for (std::size_t i = 0; i < n; i += 2u) body(i); });
        std::thread b([&] { for (std::size_t i = 1; i < n; i += 2u) body(i); });
        a.join();
        b.join();
    };
    const auto owner = std::this_thread::get_id();
    int messages = 0;
    bool on_owner = true;
    cfg.verbose = true;
    cfg.on_message = [&](MessageLevel, std::string_view) {
        ++messages;
        on_owner = on_owner && std::this_thread::get_id() == owner;
    };
    const fs::path out = dir.path / "pool.m4a";
    EXPECT(pack_file(in, out, cfg));
    EXPECT(calls > 0 && read_file(out) == reference);
    write_file(dir.path / "junk.m4a", Data(100, 'x'));
    EXPECT(!pack_file(dir.path / "junk.m4a", out, cfg));
    EXPECT(messages > 0 && on_owner);
}

void test_in_place_metadata() {
#ifndef _WIN32
    const TempDir dir("alacout_ut_meta");
    const Data cookie = make_cookie(16, 2);
    const Data src = make_mp4(cookie, stereo_packets(cookie, 3), {});
    const fs::path target = dir.path / "target.m4a";
    const fs::path link = dir.path / "link.m4a";
    write_file(target, src);
    const fs::perms p600 = fs::perms::owner_read | fs::perms::owner_write;
    fs::permissions(target, p600);
    fs::create_symlink(target, link);
#ifdef __APPLE__
    EXPECT(::setxattr(target.c_str(), "alacout.test", "hi", 2, 0, 0) == 0);
#endif
    EXPECT(pack_file(link, link, quiet()));
    EXPECT(fs::is_symlink(link) && fs::file_size(target) < src.size());
    EXPECT((fs::status(target).permissions() & fs::perms::mask) == p600);
#ifdef __APPLE__
    char value[4]{};
    EXPECT(::getxattr(target.c_str(), "alacout.test", value, sizeof(value), 0, 0) == 2 && value[0] == 'h');
#endif
    write_file(target, src);
    const fs::path fresh = dir.path / "fresh.m4a";
    const mode_t old = ::umask(027);
    EXPECT(pack_file(target, fresh, quiet()));
    ::umask(old);
    EXPECT((fs::status(fresh).permissions() & fs::perms::mask) ==
           (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read));

    // nothing to gain: same inode, same bytes
    Config best = quiet();
    for (int i = 0; i < 10; ++i) {
        const auto before = fs::file_size(fresh);
        EXPECT(pack_file(fresh, fresh, best));
        if (fs::file_size(fresh) == before) break;
    }
    struct stat a{};
    struct stat b{};
    ::stat(fresh.c_str(), &a);
    EXPECT(pack_file(fresh, fresh, best));
    ::stat(fresh.c_str(), &b);
    EXPECT(a.st_ino == b.st_ino);
#endif
}

void test_processes_in_one_folder() {
    const TempDir dir("alacout_ut_procs");
    const Data cookie = make_cookie(16, 2);
    constexpr unsigned kFiles = 8;
    std::vector<fs::path> refs;
    std::vector<fs::path> work;
    for (unsigned i = 0; i < kFiles; ++i) {
        const Data src = make_mp4(cookie, stereo_packets(cookie, 6, 100u * (i + 1u)), {});
        refs.push_back(dir.path / ("ref" + std::to_string(i) + ".m4a"));
        work.push_back(dir.path / ("work" + std::to_string(i) + ".m4a"));
        write_file(refs.back(), src);
        write_file(work.back(), src);
    }
    Config cfg = quiet();
    cfg.max_threads = 1;
#ifndef _WIN32
    std::vector<pid_t> pids;
    for (unsigned p = 0; p < 4u; ++p) {
        const pid_t pid = ::fork();
        if (pid == 0) {
            bool ok = true;
            for (unsigned i = p; i < kFiles; i += 4u) ok = pack_file(work[i], work[i], cfg) && ok;
            ::_exit(ok ? 0 : 1);
        }
        pids.push_back(pid);
    }
    for (pid_t pid : pids) {
        int status = 1;
        EXPECT(::waitpid(pid, &status, 0) == pid && status == 0);
    }
#else
    for (unsigned i = 0; i < kFiles; ++i) EXPECT(pack_file(work[i], work[i], cfg));
#endif
    for (unsigned i = 0; i < kFiles; ++i) {
        EXPECT(fs::file_size(work[i]) < fs::file_size(refs[i]));
        EXPECT(verify_equal(refs[i], work[i], cfg));
    }
    EXPECT(!verify_equal(refs[0], work[1], cfg));
    EXPECT(std::distance(fs::directory_iterator(dir.path), fs::directory_iterator()) == std::ptrdiff_t{2} * kFiles);
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int main() {
    test_bitstream();
    test_cookie_forms();
    test_packet_layouts();
    test_max_order();
    test_silence_and_noise();
    test_exact_cost();
    test_unsafe_predictors_are_refused();
    test_corrupt_packets();
    test_isobmff_layouts();
    test_uniform_sample_size();
    test_isobmff_refusals();
    test_caf();
    test_corrupt_files();
    test_threads_and_messages();
    test_in_place_metadata();
    test_processes_in_one_folder();
    if (g_failures == 0) {
        std::printf("All alacout unit tests passed.\n");
        return EXIT_SUCCESS;
    }
    std::fprintf(stderr, "%d check(s) failed.\n", g_failures);
    return EXIT_FAILURE;
}
