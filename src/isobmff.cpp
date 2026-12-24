#include "isobmff.hpp"

#include "bytes.hpp"
#include "container_io.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace alacout::isobmff {

using container::Bytes;
using container::Extent;
using container::Options;
using container::Outcome;
using container::Parallel;
using container::Report;
using container::SampleCodec;
using container::View;
using detail::read_be32;
using detail::read_be64;
using detail::TempFile;
using detail::write_be32;
using detail::write_be64;

namespace {

constexpr int kMaxBoxDepth = 16;
constexpr uint64_t kMaxMoovBytes = 256ULL * 1024ULL * 1024ULL;

struct Box {
    char fourcc[4]{};
    uint64_t start = 0;
    uint64_t header_size = 0;
    uint64_t total_size = 0;
    bool explicit_size = true;

    bool is(const char (&tag)[5]) const {
        return std::memcmp(fourcc, tag, 4) == 0;
    }
    uint64_t payload_start() const { return start + header_size; }
    uint64_t payload_size() const { return total_size > header_size ? total_size - header_size : 0; }
    uint64_t end() const { return start + total_size; }
};

bool is_padding_box(const Box& b) {
    return b.is("free") || b.is("skip") || b.is("wide");
}

bool parse_boxes_stream(std::ifstream& in, uint64_t range_start, uint64_t range_end,
                        std::vector<Box>& out, std::string& err) {
    out.clear();
    uint64_t pos = range_start;
    while (pos + 8 <= range_end) {
        uint8_t hdr[16];
        in.seekg(static_cast<std::streamoff>(pos));
        in.read(reinterpret_cast<char*>(hdr), 8);
        if (!in) { err = "truncated box header"; return false; }

        Box box;
        box.start = pos;
        const uint32_t size32 = read_be32(hdr);
        std::memcpy(box.fourcc, hdr + 4, 4);

        if (size32 == 1u) {
            if (pos + 16 > range_end) { err = "truncated largesize box header"; return false; }
            in.read(reinterpret_cast<char*>(hdr + 8), 8);
            if (!in) { err = "truncated largesize box header"; return false; }
            box.header_size = 16;
            box.total_size = read_be64(hdr + 8);
        } else if (size32 == 0u) {
            box.header_size = 8;
            box.total_size = range_end - pos;
            box.explicit_size = false;
        } else {
            box.header_size = 8;
            box.total_size = size32;
        }

        if (box.total_size < box.header_size || box.total_size > range_end - pos) {
            err = "box size out of range";
            return false;
        }
        out.push_back(box);
        pos += box.total_size;
        if (!box.explicit_size) break;
    }
    return pos == range_end;
}

bool parse_boxes_mem(const uint8_t* base, uint64_t base_file_off,
                     uint64_t range_start, uint64_t range_end,
                     std::vector<Box>& out) {
    out.clear();
    uint64_t pos = range_start;
    while (pos + 8 <= range_end) {
        const uint8_t* p = base + (pos - base_file_off);
        Box box;
        box.start = pos;
        const uint32_t size32 = read_be32(p);
        std::memcpy(box.fourcc, p + 4, 4);
        if (size32 == 1u) {
            if (pos + 16 > range_end) return false;
            box.header_size = 16;
            box.total_size = read_be64(p + 8);
        } else if (size32 == 0u) {
            box.header_size = 8;
            box.total_size = range_end - pos;
            box.explicit_size = false;
        } else {
            box.header_size = 8;
            box.total_size = size32;
        }
        if (box.total_size < box.header_size || box.total_size > range_end - pos) return false;
        out.push_back(box);
        pos += box.total_size;
        if (!box.explicit_size) break;
    }
    return pos == range_end;
}

struct StscEntry {
    uint32_t first_chunk = 0; // 1-based
    uint32_t samples_per_chunk = 0;
    uint32_t sample_desc_idx = 0;
};

struct TrackInfo {
    bool packable = false; // the codec recognised its only sample entry
    Bytes config;
    bool is_hint = false;
    bool has_stz2 = false;
    bool has_saio = false;
    bool external_dref = false;
    bool encrypted = false;

    uint32_t const_sample_size = 0;
    uint32_t sample_count = 0;
    uint64_t stsz_entries_rel = 0; // offset inside moov buffer; of the common size when there is one
    std::vector<uint32_t> sample_sizes;

    bool co64 = false;
    uint64_t stco_entries_rel = 0; // offset inside moov buffer
    uint64_t stco_type_pos = 0;    // file offset of the fourcc
    std::vector<uint64_t> chunk_offsets;

    std::vector<StscEntry> stsc;
};

struct ChunkRef {
    std::size_t track_idx = 0;
    std::size_t chunk_idx = 0;
    std::size_t mdat_idx = 0;
    uint64_t orig_offset = 0;
    uint64_t orig_size = 0;
    uint32_t first_sample = 0;
    uint32_t sample_count = 0;
    uint64_t new_offset = 0;
    uint64_t new_size = 0;
};

void probe_sample_entries(const uint8_t* stsd, std::size_t size, const SampleCodec& codec, TrackInfo& tr) {
    if (size < 8u) return;
    std::vector<Box> entries;
    (void)parse_boxes_mem(stsd, 0, 8, size, entries);
    for (const auto& e : entries) {
        tr.encrypted = tr.encrypted || e.is("enca") || e.is("encv") || e.is("enct") || e.is("encs") ||
                       e.is("drms") || e.is("drmi");
    }
    if (read_be32(stsd + 4) != 1u || entries.size() != 1u) return;
    const Box& e = entries[0];
    tr.packable = codec.probe({stsd + e.start, static_cast<std::size_t>(e.total_size)}, tr.config);
}

struct MoovStripPlan {
    std::vector<std::pair<uint64_t, uint64_t>> removed; // (rel_start, len) inside moov
    std::vector<uint64_t> prefix_len;
    std::map<uint64_t, uint64_t> dec_by_rel;
    std::map<uint64_t, Box> box_by_rel;

    void finalize() {
        std::sort(removed.begin(), removed.end());
        prefix_len.resize(removed.size() + 1u);
        prefix_len[0] = 0;
        for (std::size_t i = 0; i < removed.size(); ++i) {
            prefix_len[i + 1u] = prefix_len[i] + removed[i].second;
        }
    }

    [[nodiscard]] uint64_t shift(uint64_t rel_pos) const {
        if (removed.empty()) return rel_pos;
        const auto it = std::lower_bound(
            removed.begin(), removed.end(), rel_pos,
            [](const std::pair<uint64_t, uint64_t>& entry, uint64_t pos) { return entry.first < pos; });
        const std::size_t idx = static_cast<std::size_t>(it - removed.begin());
        return rel_pos - prefix_len[idx];
    }
};

void collect_moov_padding(const uint8_t* moov_data, uint64_t moov_start,
                          const Box& parent, uint64_t child_start,
                          std::vector<Box>& ancestors, MoovStripPlan& plan, int depth) {
    if (depth > kMaxBoxDepth) return;
    std::vector<Box> children;
    if (!parse_boxes_mem(moov_data, moov_start, child_start, parent.end(), children)) return;

    for (const auto& c : children) {
        if (is_padding_box(c) && container::all_zero(moov_data + (c.payload_start() - moov_start),
                                                     static_cast<std::size_t>(c.payload_size()))) {
            plan.removed.emplace_back(c.start - moov_start, c.total_size);
            for (const auto& anc : ancestors) {
                const uint64_t rel = anc.start - moov_start;
                plan.dec_by_rel[rel] += c.total_size;
                plan.box_by_rel.emplace(rel, anc);
            }
        } else if (c.is("trak") || c.is("mdia") || c.is("minf") || c.is("udta")) {
            ancestors.push_back(c);
            collect_moov_padding(moov_data, moov_start, c, c.payload_start(), ancestors, plan, depth + 1);
            ancestors.pop_back();
        } else if (c.is("meta") && c.payload_size() >= 12) {
            // meta is a fullbox in iso mp4 (4-byte version+flags == 0) or direct container in qt
            const uint8_t* mp = moov_data + (c.payload_start() - moov_start);
            std::vector<Box> probe;
            if (read_be32(mp) == 0u &&
                parse_boxes_mem(moov_data, moov_start, c.payload_start() + 4, c.end(), probe)) {
                ancestors.push_back(c);
                collect_moov_padding(moov_data, moov_start, c, c.payload_start() + 4, ancestors, plan, depth + 1);
                ancestors.pop_back();
            } else if (parse_boxes_mem(moov_data, moov_start, c.payload_start(), c.end(), probe)) {
                ancestors.push_back(c);
                collect_moov_padding(moov_data, moov_start, c, c.payload_start(), ancestors, plan, depth + 1);
                ancestors.pop_back();
            }
        }
    }
}

// Finds structures holding file positions that a rewrite would not update, wherever they are nested.
// `data` starts at `origin` in the file and belongs to a region ending at `end`.
const char* unknown_offsets(const uint8_t* data, std::size_t size, uint64_t origin, uint64_t end,
                            const std::vector<uint64_t>& known_tables) {
    for (std::size_t i = 4; i + 4u <= size; ++i) {
        const uint8_t* t = data + i;
        if (*t != 's' && *t != 'c' && *t != 'i' && *t != 'g' && *t != 't') continue;
        const auto is = [t](const char* tag) { return std::memcmp(t, tag, 4) == 0; };
        const uint64_t left = end - (origin + i); // from the type on
        const bool co64 = is("co64");
        if (co64 || is("stco")) {
            if (i + 12u > size) continue;
            const uint64_t count = read_be32(t + 8);
            if (count == 0u || count > (left - 12u) / (co64 ? 8u : 4u)) continue;
            if (std::find(known_tables.begin(), known_tables.end(), origin + i) == known_tables.end()) {
                return "unknown chunk offset table";
            }
        } else if (is("iloc") || is("saio") || is("gps ") || is("cmov") || is("tfra")) {
            const uint32_t len = read_be32(t - 4);
            if (len > 1u && (len < 8u || len - 4u > left)) continue;
            return is("iloc") ? "iloc item offsets" : "unknown file offsets";
        }
    }
    return nullptr;
}

const char* unknown_offsets_stream(std::ifstream& in, const Box& b, bool& read_ok) {
    constexpr std::size_t kOverlap = 16;
    std::vector<uint8_t> buf;
    uint64_t pos = b.start;
    while (true) {
        buf.resize(static_cast<std::size_t>(std::min<uint64_t>(b.end() - pos, container::kIoBuffer)));
        read_ok = container::read_at(in, pos, buf.data(), buf.size());
        if (!read_ok) return nullptr;
        if (const char* why = unknown_offsets(buf.data(), buf.size(), pos, b.end(), {})) return why;
        if (pos + buf.size() >= b.end()) return nullptr;
        pos += buf.size() - kOverlap;
    }
}

bool parse_track(const uint8_t* moov_data, uint64_t moov_start, const Box& trak,
                 const SampleCodec& codec, TrackInfo& tr, std::string& err) {
    int seen_stsd = 0;
    int seen_stsz = 0;
    int seen_stsc = 0;
    int seen_stco = 0;
    std::vector<Box> trak_ch;
    if (!parse_boxes_mem(moov_data, moov_start, trak.payload_start(), trak.end(), trak_ch)) {
        err = "malformed trak";
        return false;
    }
    for (const auto& tc : trak_ch) {
        if (!tc.is("mdia")) continue;
        std::vector<Box> mdia_ch;
        if (!parse_boxes_mem(moov_data, moov_start, tc.payload_start(), tc.end(), mdia_ch)) {
            err = "malformed mdia";
            return false;
        }
        for (const auto& mc : mdia_ch) {
            if (mc.is("hdlr") && mc.payload_size() >= 12u) {
                const uint8_t* hp = moov_data + (mc.payload_start() - moov_start);
                if (std::memcmp(hp + 8, "hint", 4) == 0) tr.is_hint = true;
                continue;
            }
            if (!mc.is("minf")) continue;
            std::vector<Box> minf_ch;
            if (!parse_boxes_mem(moov_data, moov_start, mc.payload_start(), mc.end(), minf_ch)) {
                err = "malformed minf";
                return false;
            }
            for (const auto& mnc : minf_ch) {
                if (mnc.is("dinf")) {
                    std::vector<Box> dinf_ch;
                    if (parse_boxes_mem(moov_data, moov_start, mnc.payload_start(), mnc.end(), dinf_ch)) {
                        for (const auto& dc : dinf_ch) {
                            if (dc.is("dref") && dc.payload_size() >= 8) {
                                const uint8_t* dp = moov_data + (dc.payload_start() - moov_start);
                                const uint32_t cnt = read_be32(dp + 4);
                                std::vector<Box> refs;
                                if (!parse_boxes_mem(moov_data, moov_start, dc.payload_start() + 8, dc.end(), refs) ||
                                    refs.size() != cnt) {
                                    tr.external_dref = true;
                                } else {
                                    for (const auto& r : refs) {
                                        if (r.payload_size() < 4) { tr.external_dref = true; break; }
                                        const uint8_t* rp = moov_data + (r.payload_start() - moov_start);
                                        if ((read_be32(rp) & 1u) == 0u) tr.external_dref = true;
                                    }
                                }
                            }
                        }
                    }
                    continue;
                }
                if (!mnc.is("stbl")) continue;
                std::vector<Box> stbl_ch;
                if (!parse_boxes_mem(moov_data, moov_start, mnc.payload_start(), mnc.end(), stbl_ch)) {
                    err = "malformed stbl";
                    return false;
                }
                for (const auto& sc : stbl_ch) {
                    const uint8_t* sp = moov_data + (sc.payload_start() - moov_start);
                    const uint64_t plen = sc.payload_size();
                    if (sc.is("saio")) {
                        tr.has_saio = true;
                    } else if (sc.is("stz2")) {
                        tr.has_stz2 = true;
                    } else if (sc.is("stsd")) {
                        if (++seen_stsd > 1) { err = "duplicate stsd"; return false; }
                        probe_sample_entries(sp, static_cast<std::size_t>(plen), codec, tr);
                    } else if (sc.is("stsz")) {
                        if (++seen_stsz > 1) { err = "duplicate stsz"; return false; }
                        if (plen < 12) { err = "truncated stsz"; return false; }
                        tr.const_sample_size = read_be32(sp + 4);
                        tr.sample_count = read_be32(sp + 8);
                        if (tr.const_sample_size == 0u) {
                            if (static_cast<uint64_t>(tr.sample_count) > (plen - 12u) / 4u) {
                                err = "stsz entry count out of range";
                                return false;
                            }
                            tr.stsz_entries_rel = (sc.payload_start() + 12u) - moov_start;
                            tr.sample_sizes.resize(tr.sample_count);
                            for (uint32_t i = 0; i < tr.sample_count; ++i) {
                                tr.sample_sizes[i] = read_be32(sp + 12u + static_cast<std::size_t>(i) * 4u);
                            }
                        } else {
                            tr.stsz_entries_rel = (sc.payload_start() + 4u) - moov_start;
                        }
                    } else if (sc.is("stsc")) {
                        if (++seen_stsc > 1) { err = "duplicate stsc"; return false; }
                        if (plen < 8) { err = "truncated stsc"; return false; }
                        const uint32_t cnt = read_be32(sp + 4);
                        if (static_cast<uint64_t>(cnt) > (plen - 8u) / 12u) {
                            err = "stsc entry count out of range";
                            return false;
                        }
                        tr.stsc.resize(cnt);
                        for (uint32_t i = 0; i < cnt; ++i) {
                            const uint8_t* ep = sp + 8u + static_cast<std::size_t>(i) * 12u;
                            tr.stsc[i].first_chunk = read_be32(ep);
                            tr.stsc[i].samples_per_chunk = read_be32(ep + 4);
                            tr.stsc[i].sample_desc_idx = read_be32(ep + 8);
                            if (i > 0u && tr.stsc[i].first_chunk < tr.stsc[i - 1u].first_chunk) {
                                err = "unsorted stsc";
                                return false;
                            }
                        }
                    } else if (sc.is("stco") || sc.is("co64")) {
                        if (++seen_stco > 1) { err = "duplicate stco/co64"; return false; }
                        if (plen < 8) { err = "truncated stco/co64"; return false; }
                        const bool is64 = sc.is("co64");
                        const uint32_t cnt = read_be32(sp + 4);
                        const uint64_t width = is64 ? 8u : 4u;
                        if (static_cast<uint64_t>(cnt) > (plen - 8u) / width) {
                            err = "stco/co64 entry count out of range";
                            return false;
                        }
                        tr.co64 = is64;
                        tr.stco_type_pos = sc.start + 4u;
                        tr.stco_entries_rel = (sc.payload_start() + 8u) - moov_start;
                        tr.chunk_offsets.resize(cnt);
                        for (uint32_t i = 0; i < cnt; ++i) {
                            const uint8_t* ep = sp + 8u + static_cast<std::size_t>(i) * width;
                            tr.chunk_offsets[i] = is64 ? read_be64(ep) : read_be32(ep);
                        }
                    }
                }
            }
        }
    }
    return true;
}

bool build_track_chunks(const std::vector<TrackInfo>& tracks,
                        const std::vector<Box>& mdats,
                        uint64_t file_size,
                        std::vector<ChunkRef>& chunks,
                        std::string& err) {
    chunks.clear();
    for (std::size_t ti = 0; ti < tracks.size(); ++ti) {
        const auto& tr = tracks[ti];
        if (tr.chunk_offsets.empty()) continue;
        if (tr.stsc.empty()) { err = "track has chunks but empty stsc"; return false; }

        uint32_t sample_cursor = 0;
        const std::size_t n_chunks = tr.chunk_offsets.size();
        std::size_t se = 0;
        for (std::size_t ci = 0; ci < n_chunks; ++ci) {
            const uint32_t chunk_num_1 = static_cast<uint32_t>(ci + 1u);
            // advance active stsc entry monotonically across chunks
            while (se + 1u < tr.stsc.size() && tr.stsc[se + 1u].first_chunk <= chunk_num_1) ++se;
            if (tr.stsc[se].first_chunk > chunk_num_1) { err = "invalid stsc first_chunk"; return false; }
            const uint32_t spc = tr.stsc[se].samples_per_chunk;
            if (static_cast<uint64_t>(sample_cursor) + spc > tr.sample_count) {
                err = "stsc sample count exceeds stsz";
                return false;
            }
            uint64_t bytes = 0;
            if (tr.const_sample_size > 0u) {
                bytes = static_cast<uint64_t>(spc) * tr.const_sample_size;
            } else {
                for (uint32_t k = 0; k < spc; ++k) bytes += tr.sample_sizes[sample_cursor + k];
            }

            const uint64_t off = tr.chunk_offsets[ci];
            if (off > file_size || bytes > file_size - off) {
                err = "chunk outside file";
                return false;
            }

            // mdats are sorted by ascending file offset
            std::size_t mdat_idx = mdats.size();
            if (!mdats.empty()) {
                const auto it = std::upper_bound(
                    mdats.begin(), mdats.end(), off,
                    [](uint64_t pos, const Box& b) { return pos < b.start; });
                if (it != mdats.begin()) {
                    const std::size_t mi = static_cast<std::size_t>((it - mdats.begin()) - 1);
                    if (off >= mdats[mi].payload_start() && off + bytes <= mdats[mi].end()) {
                        mdat_idx = mi;
                    } else if (mi > 0u && off >= mdats[mi - 1u].payload_start() &&
                               off + bytes <= mdats[mi - 1u].end()) {
                        mdat_idx = mi - 1u;
                    }
                }
            }
            if (mdat_idx == mdats.size()) {
                err = "chunk outside mdat";
                return false;
            }

            ChunkRef cr;
            cr.track_idx = ti;
            cr.chunk_idx = ci;
            cr.mdat_idx = mdat_idx;
            cr.orig_offset = off;
            cr.orig_size = bytes;
            cr.first_sample = sample_cursor;
            cr.sample_count = spc;
            cr.new_size = bytes;
            chunks.push_back(cr);
            sample_cursor += spc;
        }
        if (sample_cursor != tr.sample_count) {
            err = "stsc did not cover all samples";
            return false;
        }
    }

    std::sort(chunks.begin(), chunks.end(), [](const ChunkRef& a, const ChunkRef& b) {
        if (a.orig_offset != b.orig_offset) return a.orig_offset < b.orig_offset;
        return a.orig_size < b.orig_size;
    });
    for (std::size_t i = 1; i < chunks.size(); ++i) {
        if (chunks[i].orig_offset < chunks[i - 1].orig_offset + chunks[i - 1].orig_size) {
            err = "overlapping chunks in mdat";
            return false;
        }
    }
    return true;
}

// everything needed to rewrite or compare a file; mdat contents stay on disk
struct IsoFile {
    std::ifstream in;
    uint64_t size = 0;
    std::vector<Box> top;
    std::vector<uint8_t> top_padding; // 1 for padding boxes that hold only zeros
    std::size_t moov_idx = 0;
    std::vector<uint8_t> moov;
    std::vector<Box> mdats;
    std::vector<int> top_to_mdat;
    std::vector<TrackInfo> tracks;
    std::vector<ChunkRef> chunks;
    std::vector<std::vector<std::size_t>> mdat_chunks; // by ascending offset

    [[nodiscard]] const Box& moov_box() const { return top[moov_idx]; }

    [[nodiscard]] std::vector<Extent> samples(std::size_t track) const {
        const TrackInfo& tr = tracks[track];
        std::vector<Extent> out(tr.sample_sizes.size());
        for (const auto& c : chunks) {
            if (c.track_idx != track) continue;
            uint64_t at = c.orig_offset;
            for (uint32_t k = 0; k < c.sample_count; ++k) {
                Extent& e = out[c.first_sample + k];
                e.offset = at;
                e.size = tr.sample_sizes[c.first_sample + k];
                at += e.size;
            }
        }
        return out;
    }
};

Outcome refuse(std::string& err, const char* why) {
    err = why;
    return Outcome::refused;
}

// Outcome::unchanged means loaded
Outcome load(const std::filesystem::path& path, const SampleCodec& codec, IsoFile& f, std::string& err) {
    f.in.open(path, std::ios::binary | std::ios::ate);
    if (!f.in) {
        err = "cannot open file";
        return Outcome::failed;
    }
    const std::streamoff end = f.in.tellg();
    if (end <= 0) return refuse(err, "empty file");
    f.size = static_cast<uint64_t>(end);
    if (!parse_boxes_stream(f.in, 0, f.size, f.top, err)) {
        err = "damaged box structure" + (err.empty() ? std::string() : " (" + err + ")");
        return Outcome::refused;
    }

    std::size_t moovs = 0;
    f.top_to_mdat.assign(f.top.size(), -1);
    f.top_padding.assign(f.top.size(), 0);
    for (std::size_t i = 0; i < f.top.size(); ++i) {
        const Box& b = f.top[i];
        if (b.is("moof") || b.is("mfra") || b.is("sidx")) return refuse(err, "fragmented file");
        if (b.is("moov")) {
            f.moov_idx = i;
            ++moovs;
        } else if (b.is("mdat")) {
            f.top_to_mdat[i] = static_cast<int>(f.mdats.size());
            f.mdats.push_back(b);
        } else if (is_padding_box(b)) {
            f.top_padding[i] = container::zero_range(f.in, b.payload_start(), b.payload_size()) ? 1 : 0;
        }
    }
    if (moovs != 1u) return refuse(err, moovs == 0u ? "missing moov box" : "multiple moov boxes");
    const Box& moov = f.moov_box();
    if (moov.total_size > kMaxMoovBytes) return refuse(err, "moov box too large");
    f.moov.resize(static_cast<std::size_t>(moov.total_size));
    if (!container::read_at(f.in, moov.start, f.moov.data(), f.moov.size())) {
        err = "cannot read moov box";
        return Outcome::failed;
    }

    std::vector<Box> children;
    if (!parse_boxes_mem(f.moov.data(), moov.start, moov.payload_start(), moov.end(), children)) {
        return refuse(err, "malformed moov box");
    }
    for (const auto& c : children) {
        if (c.is("cmov")) return refuse(err, "compressed moov box");
        if (c.is("mvex")) return refuse(err, "fragmented file");
        if (!c.is("trak")) continue;
        TrackInfo tr;
        if (!parse_track(f.moov.data(), moov.start, c, codec, tr, err)) return Outcome::refused;
        if (tr.is_hint) return refuse(err, "hint track");
        if (tr.encrypted || tr.has_saio) return refuse(err, "encrypted track");
        if (tr.external_dref) return refuse(err, "external data reference");
        if (tr.has_stz2 || (tr.const_sample_size > 0u && tr.sample_count > f.size / tr.const_sample_size)) {
            tr.packable = false;
        }
        if (tr.packable && tr.const_sample_size > 0u) tr.sample_sizes.assign(tr.sample_count, tr.const_sample_size);
        f.tracks.push_back(std::move(tr));
    }
    std::vector<uint64_t> tables;
    for (const auto& tr : f.tracks) {
        if (tr.stco_type_pos != 0u) tables.push_back(tr.stco_type_pos);
    }
    if (const char* why = unknown_offsets(f.moov.data(), f.moov.size(), moov.start, moov.end(), tables)) {
        return refuse(err, why);
    }
    for (std::size_t i = 0; i < f.top.size(); ++i) {
        if (i == f.moov_idx || f.top_to_mdat[i] >= 0 || f.top_padding[i]) continue;
        bool read_ok = true;
        if (const char* why = unknown_offsets_stream(f.in, f.top[i], read_ok)) return refuse(err, why);
        if (!read_ok) {
            err = "cannot read box";
            return Outcome::failed;
        }
    }
    if (!build_track_chunks(f.tracks, f.mdats, f.size, f.chunks, err)) return Outcome::refused;
    f.mdat_chunks.resize(f.mdats.size());
    for (std::size_t i = 0; i < f.chunks.size(); ++i) f.mdat_chunks[f.chunks[i].mdat_idx].push_back(i);
    return Outcome::unchanged;
}

// moov without the planned padding, parent sizes adjusted
std::vector<uint8_t> strip_moov(const std::vector<uint8_t>& moov, const MoovStripPlan& plan) {
    std::vector<uint8_t> out;
    out.reserve(moov.size());
    std::size_t cur = 0;
    for (const auto& [start, len] : plan.removed) {
        out.insert(out.end(), moov.begin() + static_cast<std::ptrdiff_t>(cur),
                   moov.begin() + static_cast<std::ptrdiff_t>(start));
        cur = static_cast<std::size_t>(start + len);
    }
    out.insert(out.end(), moov.begin() + static_cast<std::ptrdiff_t>(cur), moov.end());
    for (const auto& [rel, dec] : plan.dec_by_rel) {
        const Box& b = plan.box_by_rel.at(rel);
        if (!b.explicit_size) continue;
        const std::size_t at = static_cast<std::size_t>(plan.shift(rel));
        if (b.header_size == 16u) write_be64(out.data() + at + 8u, b.total_size - dec);
        else write_be32(out.data() + at, static_cast<uint32_t>(b.total_size - dec));
    }
    return out;
}

MoovStripPlan plan_moov_strip(const IsoFile& f) {
    MoovStripPlan plan;
    std::vector<Box> ancestors = {f.moov_box()};
    collect_moov_padding(f.moov.data(), f.moov_box().start, f.moov_box(), f.moov_box().payload_start(),
                         ancestors, plan, 0);
    plan.finalize();
    return plan;
}

// moov with everything a rewrite may touch blanked out
std::vector<uint8_t> comparable_moov(const IsoFile& f) {
    const MoovStripPlan plan = plan_moov_strip(f);
    std::vector<uint8_t> out = strip_moov(f.moov, plan);
    const auto blank = [&](uint64_t rel, std::size_t len) {
        std::memset(out.data() + plan.shift(rel), 0, len);
    };
    for (const auto& tr : f.tracks) {
        if (tr.packable && !tr.sample_sizes.empty()) {
            blank(tr.stsz_entries_rel, tr.const_sample_size > 0u ? 4u : tr.sample_sizes.size() * 4u);
        }
        if (!tr.chunk_offsets.empty()) blank(tr.stco_entries_rel, tr.chunk_offsets.size() * (tr.co64 ? 8u : 4u));
    }
    return out;
}

bool write_mdat(IsoFile& f, std::size_t mi, uint64_t new_total, const std::vector<std::vector<Bytes>>& replaced,
                TempFile& tf, std::vector<char>& buf) {
    const Box& mb = f.mdats[mi];
    uint8_t hdr[16]{};
    std::memcpy(hdr + 4, "mdat", 4); // NOLINT(bugprone-not-null-terminated-result)
    if (mb.header_size == 16u) {
        write_be32(hdr, 1u);
        write_be64(hdr + 8, new_total);
    } else {
        write_be32(hdr, mb.explicit_size ? static_cast<uint32_t>(new_total) : 0u);
    }
    if (!tf.write(hdr, static_cast<std::size_t>(mb.header_size))) return false;

    uint64_t pos = mb.payload_start();
    for (std::size_t ci : f.mdat_chunks[mi]) {
        const ChunkRef& c = f.chunks[ci];
        if (!container::copy_range(f.in, tf, pos, c.orig_offset - pos, buf)) return false;
        pos = c.orig_offset + c.orig_size;
        if (c.new_size == c.orig_size) {
            if (!container::copy_range(f.in, tf, c.orig_offset, c.orig_size, buf)) return false;
            continue;
        }
        const auto& sizes = f.tracks[c.track_idx].sample_sizes;
        uint64_t at = c.orig_offset;
        for (uint32_t k = 0; k < c.sample_count; ++k) {
            const Bytes& r = replaced[c.track_idx][c.first_sample + k];
            const uint32_t old = sizes[c.first_sample + k];
            const bool ok = r.empty() ? container::copy_range(f.in, tf, at, old, buf) : tf.write(r.data(), r.size());
            if (!ok) return false;
            at += old;
        }
    }
    return container::copy_range(f.in, tf, pos, mb.end() - pos, buf);
}

} // namespace

bool is_isobmff_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    uint8_t hdr[12]{};
    if (!in || !in.read(reinterpret_cast<char*>(hdr), 12)) return false;
    const uint32_t sz = read_be32(hdr);
    if (sz != 1u && sz < 8u) return false;
    for (const char* tag : {"ftyp", "moov", "mdat", "wide", "free", "skip"}) {
        if (std::memcmp(hdr + 4, tag, 4) == 0) return true;
    }
    return false;
}

Report pack(const std::filesystem::path& input, const std::filesystem::path& output, const SampleCodec& codec,
            const Options& opt, const Parallel& parallel) {
    Report rep;
    IsoFile f;
    rep.outcome = load(input, codec, f, rep.error);
    rep.input_bytes = f.size;
    rep.output_bytes = f.size;
    if (rep.outcome != Outcome::unchanged) return rep;

    std::vector<std::vector<Bytes>> replaced(f.tracks.size());
    for (std::size_t ti = 0; ti < f.tracks.size(); ++ti) {
        if (!f.tracks[ti].packable) continue;
        ++rep.tracks;
        if (!container::repack_samples(f.in, f.samples(ti), f.tracks[ti].config, codec, opt, parallel, replaced[ti])) {
            rep.outcome = Outcome::failed;
            rep.error = "cannot read samples";
            return rep;
        }
        // a table with one common size (single packets, mostly) has no room for different ones
        auto& r = replaced[ti];
        if (f.tracks[ti].const_sample_size > 0u &&
            std::any_of(r.begin(), r.end(), [&](const Bytes& b) { return b.empty() || b.size() != r[0].size(); })) {
            std::fill(r.begin(), r.end(), Bytes());
        }
    }

    std::vector<uint64_t> mdat_total(f.mdats.size());
    for (std::size_t mi = 0; mi < f.mdats.size(); ++mi) mdat_total[mi] = f.mdats[mi].total_size;
    for (auto& c : f.chunks) {
        if (!f.tracks[c.track_idx].packable) continue;
        for (uint32_t k = 0; k < c.sample_count; ++k) {
            const Bytes& r = replaced[c.track_idx][c.first_sample + k];
            if (!r.empty()) c.new_size -= f.tracks[c.track_idx].sample_sizes[c.first_sample + k] - r.size();
        }
        mdat_total[c.mdat_idx] -= c.orig_size - c.new_size;
    }

    MoovStripPlan plan;
    std::vector<uint8_t> drop(f.top.size(), 0);
    if (opt.strip_padding) {
        plan = plan_moov_strip(f);
        drop = f.top_padding;
        // never expose an unrecognised box as the first one
        const std::size_t lead = static_cast<std::size_t>(std::find(drop.begin(), drop.end(), 0) - drop.begin());
        if (drop[0] && (lead == f.top.size() || !(f.top[lead].is("ftyp") || f.top[lead].is("moov") || f.top[lead].is("mdat")))) {
            drop[0] = 0;
        }
        for (const auto& entry : plan.removed) rep.padding_bytes += entry.second;
        for (std::size_t i = 0; i < f.top.size(); ++i) rep.padding_bytes += drop[i] ? f.top[i].total_size : 0u;
    }
    std::vector<uint8_t> moov = strip_moov(f.moov, plan);

    // final position of every chunk, gaps between chunks preserved
    uint64_t cursor = 0;
    for (std::size_t i = 0; i < f.top.size(); ++i) {
        if (drop[i]) continue;
        if (i == f.moov_idx) {
            cursor += moov.size();
        } else if (f.top_to_mdat[i] >= 0) {
            const std::size_t mi = static_cast<std::size_t>(f.top_to_mdat[i]);
            uint64_t in_pos = f.mdats[mi].payload_start();
            uint64_t out_pos = cursor + f.mdats[mi].header_size;
            for (std::size_t ci : f.mdat_chunks[mi]) {
                ChunkRef& c = f.chunks[ci];
                out_pos += c.orig_offset - in_pos;
                c.new_offset = out_pos;
                out_pos += c.new_size;
                in_pos = c.orig_offset + c.orig_size;
            }
            cursor += mdat_total[mi];
        } else {
            cursor += f.top[i].total_size;
        }
    }
    if (cursor >= f.size) {
        rep.padding_bytes = 0;
        return rep;
    }

    for (std::size_t ti = 0; ti < f.tracks.size(); ++ti) {
        const TrackInfo& tr = f.tracks[ti];
        if (!tr.packable) continue;
        uint8_t* stsz = moov.data() + plan.shift(tr.stsz_entries_rel);
        const std::size_t entries = tr.const_sample_size > 0u ? std::min<std::size_t>(tr.sample_sizes.size(), 1u)
                                                              : tr.sample_sizes.size();
        for (std::size_t s = 0; s < entries; ++s) {
            if (!replaced[ti][s].empty()) write_be32(stsz + s * 4u, static_cast<uint32_t>(replaced[ti][s].size()));
        }
    }
    std::vector<uint8_t*> stco(f.tracks.size(), nullptr);
    for (std::size_t ti = 0; ti < f.tracks.size(); ++ti) {
        if (!f.tracks[ti].chunk_offsets.empty()) stco[ti] = moov.data() + plan.shift(f.tracks[ti].stco_entries_rel);
    }
    for (const auto& c : f.chunks) {
        if (f.tracks[c.track_idx].co64) {
            write_be64(stco[c.track_idx] + c.chunk_idx * 8u, c.new_offset);
        } else if (c.new_offset > std::numeric_limits<uint32_t>::max()) {
            rep.outcome = refuse(rep.error, "chunk offset exceeds 32 bits");
            return rep;
        } else {
            write_be32(stco[c.track_idx] + c.chunk_idx * 4u, static_cast<uint32_t>(c.new_offset));
        }
    }

    rep.outcome = Outcome::failed;
    TempFile tf;
    if (!tf.create(output, rep.error)) return rep;
    std::vector<char> buf;
    for (std::size_t i = 0; i < f.top.size(); ++i) {
        if (drop[i]) continue;
        bool ok = false;
        if (i == f.moov_idx) {
            ok = tf.write(moov.data(), moov.size());
        } else if (f.top_to_mdat[i] >= 0) {
            const std::size_t mi = static_cast<std::size_t>(f.top_to_mdat[i]);
            ok = write_mdat(f, mi, mdat_total[mi], replaced, tf, buf);
        } else {
            ok = container::copy_range(f.in, tf, f.top[i].start, f.top[i].total_size, buf);
        }
        if (!ok) {
            rep.error = "cannot write output";
            return rep;
        }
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
    rep.output_bytes = cursor;
    return rep;
}

bool equal(const std::filesystem::path& a, const std::filesystem::path& b, const SampleCodec& codec,
           const Options& opt, const Parallel& parallel) {
    IsoFile fa;
    IsoFile fb;
    std::string err;
    if (load(a, codec, fa, err) != Outcome::unchanged || load(b, codec, fb, err) != Outcome::unchanged) return false;
    std::vector<char> ba;
    std::vector<char> bb;

    const auto visible = [](const IsoFile& f) {
        std::vector<std::size_t> out;
        for (std::size_t i = 0; i < f.top.size(); ++i) {
            if (!f.top_padding[i]) out.push_back(i);
        }
        return out;
    };
    const std::vector<std::size_t> top_a = visible(fa);
    const std::vector<std::size_t> top_b = visible(fb);
    if (top_a.size() != top_b.size()) return false;
    for (std::size_t i = 0; i < top_a.size(); ++i) {
        const Box& x = fa.top[top_a[i]];
        const Box& y = fb.top[top_b[i]];
        if (std::memcmp(x.fourcc, y.fourcc, 4) != 0) return false;
        if (x.is("moov") || x.is("mdat")) continue;
        if (x.payload_size() != y.payload_size() ||
            !container::same_range(fa.in, x.payload_start(), fb.in, y.payload_start(), x.payload_size(), ba, bb)) {
            return false;
        }
    }
    if (comparable_moov(fa) != comparable_moov(fb) || fa.tracks.size() != fb.tracks.size()) return false;

    // chunks in the same order, unreferenced bytes around them untouched
    for (std::size_t mi = 0; mi < fa.mdats.size(); ++mi) {
        const auto& ca = fa.mdat_chunks[mi];
        const auto& cb = fb.mdat_chunks[mi];
        if (ca.size() != cb.size()) return false;
        uint64_t pa = fa.mdats[mi].payload_start();
        uint64_t pb = fb.mdats[mi].payload_start();
        const auto same_gap = [&](uint64_t to_a, uint64_t to_b) {
            return to_a - pa == to_b - pb && container::same_range(fa.in, pa, fb.in, pb, to_a - pa, ba, bb);
        };
        for (std::size_t k = 0; k < ca.size(); ++k) {
            const ChunkRef& x = fa.chunks[ca[k]];
            const ChunkRef& y = fb.chunks[cb[k]];
            if (x.track_idx != y.track_idx || x.chunk_idx != y.chunk_idx || x.sample_count != y.sample_count) return false;
            if (!same_gap(x.orig_offset, y.orig_offset)) return false;
            pa = x.orig_offset + x.orig_size;
            pb = y.orig_offset + y.orig_size;
            if (!fa.tracks[x.track_idx].packable &&
                (x.orig_size != y.orig_size ||
                 !container::same_range(fa.in, x.orig_offset, fb.in, y.orig_offset, x.orig_size, ba, bb))) {
                return false;
            }
        }
        if (!same_gap(fa.mdats[mi].end(), fb.mdats[mi].end())) return false;
    }

    for (std::size_t ti = 0; ti < fa.tracks.size(); ++ti) {
        const TrackInfo& x = fa.tracks[ti];
        const TrackInfo& y = fb.tracks[ti];
        if (x.packable != y.packable || x.config != y.config) return false;
        if (x.packable &&
            !container::same_samples(fa.in, fa.samples(ti), fb.in, fb.samples(ti), x.config, codec, opt, parallel)) {
            return false;
        }
    }
    return true;
}

} // namespace alacout::isobmff
