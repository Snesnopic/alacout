#ifndef ALACOUT_ISOBMFF_HPP
#define ALACOUT_ISOBMFF_HPP

#include "container.hpp"

#include <filesystem>

// MP4/M4A/MOV rewriter: codec-agnostic, only depends on container.hpp, temp_file.hpp and bytes.hpp.
namespace alacout::isobmff {

bool is_isobmff_file(const std::filesystem::path& path);

container::Report pack(const std::filesystem::path& input, const std::filesystem::path& output,
                       const container::SampleCodec& codec, const container::Options& opt,
                       const container::Parallel& parallel);

// Same boxes, same samples; only padding, sample sizes of codec tracks and chunk offsets may differ.
bool equal(const std::filesystem::path& a, const std::filesystem::path& b, const container::SampleCodec& codec,
           const container::Options& opt, const container::Parallel& parallel);

} // namespace alacout::isobmff

#endif // ALACOUT_ISOBMFF_HPP
