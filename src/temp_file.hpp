#ifndef ALACOUT_TEMP_FILE_HPP
#define ALACOUT_TEMP_FILE_HPP

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <string>

namespace alacout::detail {

// Exclusive temporary next to the target, renamed over it on commit and removed otherwise.
class TempFile {
public:
    TempFile() = default;
    ~TempFile();
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    bool create(const std::filesystem::path& target, std::string& err);
    bool write(const void* data, std::size_t len);
    bool close(std::string& err); // everything on disk, readable through path()
    bool commit(std::string& err);
    [[nodiscard]] const std::filesystem::path& path() const { return tmp_; }

private:
    void cleanup();
    std::filesystem::path tmp_;
    std::filesystem::path target_;
    std::FILE* fp_ = nullptr;
};

// Copies through a TempFile; does nothing when both paths name the same file.
bool copy_file_atomic(const std::filesystem::path& from, const std::filesystem::path& to, std::string& err);

} // namespace alacout::detail

#endif // ALACOUT_TEMP_FILE_HPP
