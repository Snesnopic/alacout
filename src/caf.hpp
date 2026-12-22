#ifndef ALACOUT_CAF_HPP
#define ALACOUT_CAF_HPP

#include "container.hpp"

#include <filesystem>

// Core Audio Format rewriter, as codec-agnostic as isobmff.hpp.
namespace alacout::caf {

bool is_caf_file(const std::filesystem::path& path);

container::Report pack(const std::filesystem::path& input, const std::filesystem::path& output,
                       const container::SampleCodec& codec, const container::Options& opt,
                       const container::Parallel& parallel);

bool equal(const std::filesystem::path& a, const std::filesystem::path& b, const container::SampleCodec& codec,
           const container::Options& opt, const container::Parallel& parallel);

} // namespace alacout::caf

#endif // ALACOUT_CAF_HPP
