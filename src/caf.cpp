#include "caf.hpp"

#include "bytes.hpp"
#include "container_io.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace alacout::caf {

using container::Bytes;
using container::Extent;
using container::Options;
using container::Outcome;
using container::Parallel;
using container::Report;
using container::SampleCodec;
using detail::read_be32;
using detail::read_be64;
using detail::TempFile;
using detail::write_be64;

namespace {

constexpr uint64_t kFileHeader = 8;
constexpr uint64_t kChunkHeader = 12;
constexpr uint64_t kPaktHeader = 24;
constexpr uint64_t kEditCount = 4;
constexpr uint64_t kMaxTable = 256ULL * 1024ULL * 1024ULL;

struct Chunk {
    char type[4]{};
    uint64_t start = 0;
    uint64_t size = 0; // payload
    bool open_ended = false;

    bool is(const char* tag) const { return std::memcmp(type, tag, 4) == 0; }
    uint64_t payload() const { return start + kChunkHeader; }
};

struct CafFile {
    std::ifstream in;
    uint64_t size = 0;
    std::vector<Chunk> chunks;
    std::vector<uint8_t> padding; // 1 for free chunks that hold only zeros
    std::size_t data = 0;
    std::size_t pakt = 0;
    bool packable = false;
    Bytes config;
    Bytes table;              // whole pakt payload
    std::size_t table_end = 0; // end of the last packet entry
    std::vector<Extent> packets;
    uint64_t packets_end = 0;
};

Outcome refuse(std::string& err, const char* why) {
    err = why;
    return Outcome::refused;
}

bool read_varint(const Bytes& b, std::size_t& at, uint32_t& out) {
    uint64_t v = 0;
    for (int i = 0; i < 5; ++i) {
        if (at >= b.size()) return false;
        const uint8_t c = b[at++];
        v = (v << 7u) | (c & 0x7Fu);
        if ((c & 0x80u) == 0) {
            out = static_cast<uint32_t>(v);
            return v <= std::numeric_limits<uint32_t>::max();
        }
    }
    return false;
}

void append_varint(Bytes& b, uint32_t v) {
    unsigned shift = 28;
    while (shift > 0 && (v >> shift) == 0) shift -= 7u;
    for (; shift > 0; shift -= 7u) b.push_back(static_cast<uint8_t>(0x80u | ((v >> shift) & 0x7Fu)));
    b.push_back(static_cast<uint8_t>(v & 0x7Fu));
}

// Outcome::unchanged means loaded
Outcome load(const std::filesystem::path& path, const SampleCodec& codec, CafFile& f, std::string& err) {
    f.in.open(path, std::ios::binary | std::ios::ate);
    if (!f.in) {
        err = "cannot open file";
        return Outcome::failed;
    }
    const std::streamoff end = f.in.tellg();
    if (end < static_cast<std::streamoff>(kFileHeader)) return refuse(err, "truncated file");
    f.size = static_cast<uint64_t>(end);

    std::size_t datas = 0;
    std::size_t pakts = 0;
    std::size_t descs = 0;
    std::size_t kukis = 0;
    std::size_t desc = 0;
    std::size_t kuki = 0;
    uint64_t pos = kFileHeader;
    while (pos < f.size) {
        uint8_t hdr[kChunkHeader];
        if (f.size - pos < kChunkHeader || !container::read_at(f.in, pos, hdr, sizeof(hdr))) {
            return refuse(err, "truncated chunk header");
        }
        Chunk c;
        std::memcpy(c.type, hdr, 4);
        c.start = pos;
        c.size = read_be64(hdr + 4);
        const uint64_t room = f.size - pos - kChunkHeader;
        if (c.is("data") && c.size == std::numeric_limits<uint64_t>::max()) {
            c.open_ended = true;
            c.size = room;
        }
        if (c.size > room) return refuse(err, "chunk size out of range");
        const std::size_t idx = f.chunks.size();
        if (c.is("data")) { ++datas; f.data = idx; }
        if (c.is("pakt")) { ++pakts; f.pakt = idx; }
        if (c.is("desc")) { ++descs; desc = idx; }
        if (c.is("kuki")) { ++kukis; kuki = idx; }
        f.padding.push_back(c.is("free") && container::zero_range(f.in, c.payload(), c.size) ? 1 : 0);
        f.chunks.push_back(c);
        pos = c.payload() + c.size;
    }
    if (datas != 1u || descs != 1u || pakts > 1u || kukis > 1u) return refuse(err, "missing or repeated chunks");
    const Chunk& d = f.chunks[desc];
    if (d.size != 32u) return refuse(err, "malformed desc chunk");
    if (pakts == 0u || kukis == 0u || f.chunks[kuki].size > 65536u) return Outcome::unchanged;

    Bytes description(static_cast<std::size_t>(32u + f.chunks[kuki].size));
    if (!container::read_at(f.in, d.payload(), description.data(), 32u) ||
        !container::read_at(f.in, f.chunks[kuki].payload(), description.data() + 32, description.size() - 32u)) {
        err = "cannot read chunk";
        return Outcome::failed;
    }
    // packets of variable size and constant duration, the only layout the table below covers
    if (read_be32(description.data() + 16) != 0u || read_be32(description.data() + 20) == 0u) return Outcome::unchanged;
    if (!codec.probe({description.data(), description.size()}, f.config)) return Outcome::unchanged;

    const Chunk& p = f.chunks[f.pakt];
    const Chunk& data = f.chunks[f.data];
    if (p.size < kPaktHeader || p.size > kMaxTable) return refuse(err, "malformed packet table");
    if (data.size < kEditCount) return refuse(err, "malformed data chunk");
    f.table.resize(static_cast<std::size_t>(p.size));
    if (!container::read_at(f.in, p.payload(), f.table.data(), f.table.size())) {
        err = "cannot read chunk";
        return Outcome::failed;
    }
    const uint64_t count = read_be64(f.table.data());
    if (count > p.size - kPaktHeader) return refuse(err, "malformed packet table");
    f.packets.resize(static_cast<std::size_t>(count));
    std::size_t at = kPaktHeader;
    uint64_t offset = data.payload() + kEditCount;
    for (auto& e : f.packets) {
        if (!read_varint(f.table, at, e.size)) return refuse(err, "malformed packet table");
        e.offset = offset;
        offset += e.size;
        if (offset > data.payload() + data.size) return refuse(err, "packets exceed the data chunk");
    }
    f.table_end = at;
    f.packets_end = offset;
    f.packable = true;
    return Outcome::unchanged;
}

bool write_chunk_header(TempFile& tf, const Chunk& c, uint64_t size) {
    uint8_t hdr[kChunkHeader];
    std::memcpy(hdr, c.type, 4);
    write_be64(hdr + 4, c.open_ended ? std::numeric_limits<uint64_t>::max() : size);
    return tf.write(hdr, sizeof(hdr));
}

} // namespace

bool is_caf_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    char hdr[8]{};
    return in && in.read(hdr, 8) && std::memcmp(hdr, "caff\0\1", 6) == 0;
}

Report pack(const std::filesystem::path& input, const std::filesystem::path& output, const SampleCodec& codec,
            const Options& opt, const Parallel& parallel) {
    Report rep;
    CafFile f;
    rep.outcome = load(input, codec, f, rep.error);
    rep.input_bytes = f.size;
    rep.output_bytes = f.size;
    if (rep.outcome != Outcome::unchanged || (!f.packable && !opt.strip_padding)) return rep;

    std::vector<Bytes> replaced;
    Bytes table;
    uint64_t data_size = f.chunks[f.data].size;
    if (f.packable) {
        rep.tracks = 1;
        if (!container::repack_samples(f.in, f.packets, f.config, codec, opt, parallel, replaced)) {
            rep.outcome = Outcome::failed;
            rep.error = "cannot read samples";
            return rep;
        }
        table.assign(f.table.begin(), f.table.begin() + kPaktHeader);
        for (std::size_t i = 0; i < f.packets.size(); ++i) {
            const uint32_t old = f.packets[i].size;
            const uint32_t now = replaced[i].empty() ? old : static_cast<uint32_t>(replaced[i].size());
            append_varint(table, now);
            data_size -= old - now;
        }
        table.insert(table.end(), f.table.begin() + static_cast<std::ptrdiff_t>(f.table_end), f.table.end());
    }

    uint64_t total = kFileHeader;
    uint64_t padding = 0;
    const auto dropped = [&](std::size_t i) { return opt.strip_padding && f.padding[i] != 0; };
    for (std::size_t i = 0; i < f.chunks.size(); ++i) {
        const Chunk& c = f.chunks[i];
        if (dropped(i)) {
            padding += kChunkHeader + c.size;
            continue;
        }
        total += kChunkHeader + (i == f.data ? data_size : (f.packable && i == f.pakt ? table.size() : c.size));
    }
    if (total >= f.size) return rep;
    rep.padding_bytes = padding;

    rep.outcome = Outcome::failed;
    TempFile tf;
    if (!tf.create(output, rep.error)) return rep;
    std::vector<char> buf;
    bool ok = container::copy_range(f.in, tf, 0, kFileHeader, buf);
    for (std::size_t i = 0; ok && i < f.chunks.size(); ++i) {
        const Chunk& c = f.chunks[i];
        if (dropped(i)) continue;
        if (!f.packable || (i != f.data && i != f.pakt)) {
            ok = container::copy_range(f.in, tf, c.start, kChunkHeader + c.size, buf);
        } else if (i == f.pakt) {
            ok = write_chunk_header(tf, c, table.size()) && tf.write(table.data(), table.size());
        } else {
            ok = write_chunk_header(tf, c, data_size) && container::copy_range(f.in, tf, c.payload(), kEditCount, buf);
            for (std::size_t k = 0; ok && k < f.packets.size(); ++k) {
                const Extent& e = f.packets[k];
                ok = replaced[k].empty() ? container::copy_range(f.in, tf, e.offset, e.size, buf)
                                         : tf.write(replaced[k].data(), replaced[k].size());
            }
            ok = ok && container::copy_range(f.in, tf, f.packets_end, c.payload() + c.size - f.packets_end, buf);
        }
    }
    if (!ok) {
        rep.error = "cannot write output";
        return rep;
    }
    if (!tf.close(rep.error)) return rep;
    // windows cannot replace a file that is still open
    f.in.close();
    if (!equal(input, tf.path(), codec, opt, parallel)) {
        rep.error = "written file failed verification";
        return rep;
    }
    if (!tf.commit(rep.error)) return rep;
    rep.outcome = Outcome::written;
    rep.output_bytes = total;
    return rep;
}

bool equal(const std::filesystem::path& a, const std::filesystem::path& b, const SampleCodec& codec,
           const Options& opt, const Parallel& parallel) {
    CafFile fa;
    CafFile fb;
    std::string err;
    if (load(a, codec, fa, err) != Outcome::unchanged || load(b, codec, fb, err) != Outcome::unchanged) return false;
    if (fa.packable != fb.packable || fa.config != fb.config) return false;
    std::vector<char> ba;
    std::vector<char> bb;
    if (!container::same_range(fa.in, 0, fb.in, 0, kFileHeader, ba, bb)) return false;

    std::size_t i = 0;
    std::size_t j = 0;
    while (true) {
        while (i < fa.chunks.size() && fa.padding[i]) ++i;
        while (j < fb.chunks.size() && fb.padding[j]) ++j;
        if (i == fa.chunks.size() || j == fb.chunks.size()) break;
        const Chunk& x = fa.chunks[i];
        const Chunk& y = fb.chunks[j];
        if (!x.is(y.type) || x.open_ended != y.open_ended) return false;
        const bool special = fa.packable && (i == fa.data || i == fa.pakt);
        if (!special && (x.size != y.size ||
                         !container::same_range(fa.in, x.payload(), fb.in, y.payload(), x.size, ba, bb))) {
            return false;
        }
        ++i;
        ++j;
    }
    if (i != fa.chunks.size() || j != fb.chunks.size()) return false;
    if (!fa.packable) return true;

    if (!std::equal(fa.table.begin(), fa.table.begin() + kPaktHeader, fb.table.begin()) ||
        !std::equal(fa.table.begin() + static_cast<std::ptrdiff_t>(fa.table_end), fa.table.end(),
                    fb.table.begin() + static_cast<std::ptrdiff_t>(fb.table_end), fb.table.end())) {
        return false;
    }
    const Chunk& x = fa.chunks[fa.data];
    const Chunk& y = fb.chunks[fb.data];
    const uint64_t tail = x.payload() + x.size - fa.packets_end;
    return tail == y.payload() + y.size - fb.packets_end &&
           container::same_range(fa.in, x.payload(), fb.in, y.payload(), kEditCount, ba, bb) &&
           container::same_range(fa.in, fa.packets_end, fb.in, fb.packets_end, tail, ba, bb) &&
           container::same_samples(fa.in, fa.packets, fb.in, fb.packets, fa.config, codec, opt, parallel);
}

} // namespace alacout::caf
