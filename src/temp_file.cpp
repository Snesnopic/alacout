#include "temp_file.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <random>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <copyfile.h>
#elif defined(__linux__)
#include <sys/xattr.h>
#endif
#endif

namespace alacout::detail {

namespace {

std::filesystem::path resolve_replace_target(const std::filesystem::path& target) {
    std::error_code ec;
    if (std::filesystem::is_symlink(target, ec) && !ec) {
        std::filesystem::path resolved = std::filesystem::canonical(target, ec);
        if (!ec && !resolved.empty()) return resolved;
    }
    return target;
}

uint64_t random_u64() {
    try {
        std::random_device rd;
        const uint64_t hi = static_cast<uint64_t>(rd());
        const uint64_t lo = static_cast<uint64_t>(rd());
        return (hi << 32u) ^ lo;
    } catch (...) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        return static_cast<uint64_t>(now) * 6364136223846793005ULL + 1442695040888963407ULL;
    }
}

void copy_file_metadata(const std::filesystem::path& src, const std::filesystem::path& dst) {
    std::error_code ec;
    const auto st = std::filesystem::status(src, ec);
    if (ec || !std::filesystem::is_regular_file(st)) return;

#if defined(__APPLE__)
    (void)copyfile(src.c_str(), dst.c_str(), nullptr, COPYFILE_XATTR);
#elif defined(__linux__)
    const ssize_t list_len = listxattr(src.c_str(), nullptr, 0);
    if (list_len > 0) {
        std::vector<char> names(static_cast<std::size_t>(list_len));
        const ssize_t got = listxattr(src.c_str(), names.data(), names.size());
        if (got > 0) {
            std::size_t off = 0;
            const std::size_t end = static_cast<std::size_t>(got);
            std::vector<char> val;
            while (off < end) {
                const char* key = names.data() + off;
                const std::size_t klen = std::char_traits<char>::length(key);
                off += klen + 1u;
                if (klen == 0) continue;
                const ssize_t vlen = getxattr(src.c_str(), key, nullptr, 0);
                if (vlen < 0) continue;
                val.resize(static_cast<std::size_t>(vlen));
                if (vlen == 0 || getxattr(src.c_str(), key, val.data(), val.size()) == vlen) {
                    (void)setxattr(dst.c_str(), key, val.data(), val.size(), 0);
                }
            }
        }
    }
#endif
    // last, since a read-only mode would block the attributes
    std::filesystem::permissions(dst, st.permissions(), std::filesystem::perm_options::replace, ec);
}

bool atomic_replace_file(const std::filesystem::path& tmp,
                         const std::filesystem::path& target,
                         std::string& err) {
    copy_file_metadata(target, tmp);
#ifdef _WIN32
    if (!MoveFileExW(tmp.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        err = "atomic replace failed";
        return false;
    }
    return true;
#else
    std::error_code ec;
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        err = "atomic rename failed";
        return false;
    }
    return true;
#endif
}

} // namespace

TempFile::~TempFile() {
    cleanup();
}

void TempFile::cleanup() {
    if (fp_) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
    if (!tmp_.empty()) {
        std::error_code ec;
        std::filesystem::remove(tmp_, ec);
        tmp_.clear();
    }
}

bool TempFile::create(const std::filesystem::path& target, std::string& err) {
    cleanup();
    target_ = resolve_replace_target(target);
    const std::filesystem::path parent = target_.parent_path();
#ifndef _WIN32
    // keep existing overwrites private (0600) until metadata is copied; let umask govern new files
    std::error_code ex_ec;
    const mode_t create_mode = std::filesystem::exists(target_, ex_ec) ? 0600 : 0666;
#endif

    for (int attempt = 0; attempt < 64; ++attempt) {
        char name[64];
        std::snprintf(name, sizeof(name), ".alacout-%016llx.tmp", static_cast<unsigned long long>(random_u64()));
        std::filesystem::path cand = parent / name;

#ifdef _WIN32
        HANDLE h = CreateFileW(cand.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            err = "cannot create temporary file";
            return false;
        }
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_WRONLY | _O_BINARY);
        if (fd < 0) {
            CloseHandle(h);
            std::error_code ec;
            std::filesystem::remove(cand, ec);
            err = "cannot open temporary file handle";
            return false;
        }
        std::FILE* f = _fdopen(fd, "wb");
        if (!f) {
            _close(fd);
            std::error_code ec;
            std::filesystem::remove(cand, ec);
            err = "cannot wrap temporary file stream";
            return false;
        }
#else
        const int fd = ::open(cand.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, create_mode);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            err = "cannot create temporary file";
            return false;
        }
        std::FILE* f = ::fdopen(fd, "wb");
        if (!f) {
            ::close(fd);
            std::error_code ec;
            std::filesystem::remove(cand, ec);
            err = "cannot wrap temporary file stream";
            return false;
        }
#endif
        tmp_ = std::move(cand);
        fp_ = f;
        return true;
    }

    err = "cannot allocate unique temporary file";
    return false;
}

bool TempFile::write(const void* data, std::size_t len) {
    if (len == 0) return true;
    return fp_ != nullptr && std::fwrite(data, 1, len, fp_) == len;
}

bool TempFile::close(std::string& err) {
    if (tmp_.empty()) {
        err = "temporary file not open";
        return false;
    }
    if (!fp_) return true;
    const bool flush_ok = std::fflush(fp_) == 0;
    const bool close_ok = std::fclose(fp_) == 0;
    fp_ = nullptr;
    if (!flush_ok || !close_ok) {
        cleanup();
        err = "write failed";
        return false;
    }
    return true;
}

bool TempFile::commit(std::string& err) {
    if (!close(err)) return false;
    const std::filesystem::path tmp = std::move(tmp_);
    tmp_.clear();
    return atomic_replace_file(tmp, target_, err);
}

bool copy_file_atomic(const std::filesystem::path& from, const std::filesystem::path& to, std::string& err) {
    std::error_code ec;
    if (from == to || std::filesystem::equivalent(from, to, ec)) return true;
    std::ifstream in(from, std::ios::binary);
    TempFile tf;
    if (!in) {
        err = "cannot open input";
        return false;
    }
    if (!tf.create(to, err)) return false;
    std::vector<char> buf(1u << 20u);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        if (!tf.write(buf.data(), static_cast<std::size_t>(in.gcount()))) {
            err = "write failed";
            return false;
        }
    }
    if (!in.eof()) {
        err = "read failed";
        return false;
    }
    in.close();
    return tf.commit(err);
}

} // namespace alacout::detail
