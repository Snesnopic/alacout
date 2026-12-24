# alacout

Lossless ALAC recompressor for MP4 (`.m4a`, `.mp4`, `.mov`) and CAF (`.caf`), written in C++17 with zero external dependencies.

Part of the [chisel](https://github.com/Snesnopic/chisel) ecosystem.

## What it does

`alacout` decodes every ALAC packet and searches for better parameters for it: stereo matrix, predictor order and coefficients, `denShift`, `pbFactor` and the number of raw low bytes. The result is still plain ALAC:

- same PCM, bit for bit
- same packets: same count, samples per packet and timestamps
- same `alac` cookie, metadata and other tracks

A new packet is decoded again and compared before it is kept, and only if it is smaller than the original. A file is only written when it gets smaller; a second pass never makes it larger.

Packets are independent, so they are processed in parallel. The output does not depend on the number of threads.

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Binary: `build/bin/alacout`
Static library target: `alacout_lib`

CMake options:
- `ALACOUT_BUILD_CLI` (default `ON` at top level, `OFF` as a subdirectory)
- `ALACOUT_BUILD_TESTS` (default `ON` at top level, `OFF` as a subdirectory)
- `ALACOUT_BUILD_FUZZER` (default `OFF`, Clang with libFuzzer)

## CLI usage

```bash
alacout input.m4a output.m4a           # write to output
alacout input.m4a                      # atomic in-place replacement
alacout --effort 5 input.m4a           # smaller and much slower
alacout --max-order 8 input.m4a        # predictors no longer than Apple's
alacout --verify input.m4a output.m4a  # lossless check
```

Options: `-e`/`--effort <1-5>`, `--max-order <1-30>`, `-t`/`--threads <N>`, `--strip-padding`, `-v`/`--verbose`, `--verify <A> <B>`, `-h`/`--help`, `--version`.

### Effort levels

Measured on 14 clips of 20 s (16 and 24 bit, 44.1 to 176.4 kHz, encoded by Apple's encoder) on an Apple M2 Pro:

| Effort | Size | CPU s per minute of music |
|---|---|---|
| 1 | −2.41% | 3.7 |
| 2 | −2.57% | 7.0 |
| 3 (default) | −2.71% | 11.3 |
| 4 | −2.79% | 28.2 |
| 5 | −2.81% | 101.7 |
| 3, `--max-order 8` | −1.77% | 7.7 |
| 3, `--max-order 4` | −0.92% | 5.9 |

## Compatibility

- **Predictor order.** Apple's encoder only writes orders 4 and 8; the format allows up to 30. Orders up to 30 are decoded correctly by ffmpeg, CoreAudio and Apple's reference decoder, but **iPods, AirPlay receivers and car stereos are untested**. Use `--max-order 8` if a file has to play on such a device; it gives up about a third of the gain.
- **Other parameters Apple's encoder does not write.** Finer stereo weights, and 24-bit packets without raw low bytes. Both are decoded correctly by the same three decoders, and untested on hardware players.
- **Cookie.** It is kept byte for byte, so its `avgBitRate` and `maxFrameBytes` fields still describe the original file and end up slightly too high. Both are informative, and a `maxFrameBytes` larger than needed is safe.
- **Overflow.** Parameters that make the predictor leave 32-bit arithmetic are never written, because decoders are free to disagree there.
- **Codes that decoders read differently.** ffmpeg and Apple's decoders do not agree on a few rare cases: a residual of +32768 right after a run of zeros, zero runs when the cookie's `kb` is very small, a residual of −2³¹, raw low bytes at 16 or 20 bit, `pbFactor` 0, uncompressed 32-bit stereo. None of these is ever written, and packets that already contain the first five are left alone.

## What was tested

- 16 and 24-bit stereo: real music, 48 whole tracks from 22 to 192 kHz (about 2.6% smaller on average).
- Mono, 3 to 8 channels, 20 and 32 bit: **only files generated** with `afconvert` and ffmpeg from real music.
- Every result is compared with the original through ffmpeg and, on macOS, CoreAudio (`scripts/check_file.sh`, `scripts/test_matrix.sh`).
- The same files were also compared packet by packet with [Apple's reference decoder](https://github.com/macosforge/alac). It is not part of this repository; to repeat the check, build with `-DALACOUT_APPLE_ALAC_DIR=<checkout>` and run `apple_reference <original> <repacked>`.

## Left untouched

- Packets that are damaged, use an unknown layout, overflow the predictor, or are read differently by ffmpeg and Apple.
- Fragmented MP4 (`moof`), encrypted tracks, external data references and RTP `hint` tracks: the whole file is refused.
- MP4 files with file positions `alacout` would not update, wherever they are nested: `iloc`, `saio`, `tfra`, `gps `, `cmov`, or a chunk offset table outside a track. The whole file is refused.
- `free`/`skip`/`wide` boxes and CAF `free` chunks. `--strip-padding` drops the ones that are empty or hold only zeros; any other content stays, and `--verify` reports it if it is missing.
- Matroska is not supported. `pack_packet` handles single packets for callers with their own container code.

## Library usage

```cpp
#include <alacout.hpp>

alacout::Config cfg;
cfg.effort = 3;
cfg.parallel_for = [&](std::size_t n, const std::function<void(std::size_t)>& body) {
    pool.parallel_for(n, body);
};
cfg.on_message = [&](alacout::MessageLevel level, std::string_view text) {
    // always invoked on the thread that called pack_file()
};

alacout::Stats stats;
bool ok = alacout::pack_file("input.m4a", "output.m4a", cfg, &stats);

// one packet at a time, with the cookie from the container
alacout::PacketResult r = alacout::pack_packet(cookie, cookie_size, packet, packet_size, cfg);
```

## License

MIT
