#include "alacout.hpp"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#ifndef ALACOUT_VERSION
#define ALACOUT_VERSION "1.0.0"
#endif

namespace {

void print_help() {
    std::fprintf(stderr,
        "Usage: alacout [options] <input> [output]\n"
        "       alacout --verify <file_a> <file_b>\n\n"
        "Losslessly recompresses ALAC audio in MP4/M4A/MOV and CAF files. The result is still ALAC.\n"
        "If [output] is omitted, <input> is replaced atomically, and only when it gets smaller.\n\n"
        "Options:\n"
        "  -e, --effort <1-5>         search effort (default 3)\n"
        "      --max-order <1-30>     longest predictor written (default 30; Apple's encoder uses 4 and 8)\n"
        "  -t, --threads <N>          worker threads (0 = auto)\n"
        "      --strip-padding        also drop free/skip/wide boxes and CAF free chunks that hold no data\n"
        "      --verify <A> <B>       check that two files hold the same audio and metadata\n"
        "  -v, --verbose              print statistics\n"
        "  -h, --help                 show this help and exit\n"
        "      --version              print version and exit\n");
}

bool to_ascii_flag(const std::filesystem::path& p, std::string& out) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    out.clear();
    out.reserve(w.size());
    for (wchar_t ch : w) {
        if (static_cast<unsigned int>(ch) > 0x7Fu) return false;
        out.push_back(static_cast<char>(ch));
    }
    return true;
#else
    out = p.native();
    return true;
#endif
}

bool parse_number(const std::filesystem::path& p, long lo, long hi, long& out) {
    std::string s;
    if (!to_ascii_flag(p, s) || s.empty()) return false;
    char* end = nullptr;
    out = std::strtol(s.c_str(), &end, 10);
    return end && *end == '\0' && out >= lo && out <= hi;
}

int run_cli(const std::vector<std::filesystem::path>& args) {
    if (args.empty()) {
        print_help();
        return EXIT_SUCCESS;
    }
    alacout::Config cfg;
    bool verify_mode = false;
    bool options_done = false;
    std::vector<std::filesystem::path> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string arg;
        if (options_done || !to_ascii_flag(args[i], arg) || arg.size() < 2u || arg[0] != '-') {
            pos.push_back(args[i]);
            continue;
        }
        if (arg == "-h" || arg == "--help") {
            print_help();
            return EXIT_SUCCESS;
        }
        if (arg == "--version") {
            std::printf("alacout %s\n", ALACOUT_VERSION);
            return EXIT_SUCCESS;
        }
        const bool effort = arg == "-e" || arg == "--effort";
        const bool order = arg == "--max-order";
        const bool threads = arg == "-t" || arg == "--threads";
        if (effort || order || threads) {
            long v = 0;
            ++i;
            if (i >= args.size() || !parse_number(args[i], threads ? 0 : 1, effort ? 5 : (order ? 30 : 1024), v)) {
                std::fprintf(stderr, "Error: %s needs a valid number\n", arg.c_str());
                return EXIT_FAILURE;
            }
            if (effort) cfg.effort = static_cast<int>(v);
            else if (order) cfg.max_order = static_cast<unsigned>(v);
            else cfg.max_threads = static_cast<unsigned>(v);
        } else if (arg == "-v" || arg == "--verbose") {
            cfg.verbose = true;
        } else if (arg == "--strip-padding") {
            cfg.strip_padding = true;
        } else if (arg == "--verify") {
            verify_mode = true;
        } else if (arg == "--") {
            options_done = true;
        } else {
            std::fprintf(stderr, "Error: unknown option '%s'\n", arg.c_str());
            return EXIT_FAILURE;
        }
    }

    if (verify_mode) {
        if (pos.size() != 2u) {
            std::fprintf(stderr, "Error: --verify requires two file paths\n");
            return EXIT_FAILURE;
        }
        const bool ok = alacout::verify_equal(pos[0], pos[1], cfg);
        std::printf("%s\n", ok ? "OK" : "MISMATCH");
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    if (pos.empty() || pos.size() > 2u) {
        print_help();
        return EXIT_FAILURE;
    }

    const std::filesystem::path& input = pos[0];
    const std::filesystem::path& output = (pos.size() == 2u) ? pos[1] : input;

    alacout::Stats st;
    if (!alacout::pack_file(input, output, cfg, &st)) {
        return EXIT_FAILURE;
    }

    if (cfg.verbose) {
        const double pct = st.input_bytes
            ? 100.0 * (static_cast<double>(st.output_bytes) / static_cast<double>(st.input_bytes) - 1.0)
            : 0.0;
        const std::string fname = input.filename().u8string();
        std::printf("%s: %llu -> %llu bytes (%.2f%%) | tracks=%llu packets=%llu shrunk=%llu skipped=%llu\n",
                    fname.c_str(),
                    static_cast<unsigned long long>(st.input_bytes),
                    static_cast<unsigned long long>(st.output_bytes),
                    pct,
                    static_cast<unsigned long long>(st.alac_tracks),
                    static_cast<unsigned long long>(st.packets_total),
                    static_cast<unsigned long long>(st.packets_shrunk),
                    static_cast<unsigned long long>(st.packets_skipped));
    }
    return EXIT_SUCCESS;
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    try {
        std::vector<std::filesystem::path> args;
        args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0u);
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        return run_cli(args);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Error: %s\n", e.what());
        return EXIT_FAILURE;
    } catch (...) {
        std::fprintf(stderr, "Error: unknown exception\n");
        return EXIT_FAILURE;
    }
}
#else
int main(int argc, char** argv) {
    try {
        std::vector<std::filesystem::path> args;
        args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0u);
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        return run_cli(args);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Error: %s\n", e.what());
        return EXIT_FAILURE;
    } catch (...) {
        std::fprintf(stderr, "Error: unknown exception\n");
        return EXIT_FAILURE;
    }
}
#endif
