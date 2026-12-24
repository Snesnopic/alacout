#!/usr/bin/env bash
# Repacks one file and checks the result against independent decoders.
# Usage: scripts/check_file.sh <alacout> <file> [alacout options...]
set -uo pipefail

BIN="$1"; SRC="$2"; shift 2
EXT="${SRC##*.}"; NAME="$(basename "$SRC")"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
FAIL=0
fail() { FAIL=1; echo "FAIL $NAME: $1"; }

"$BIN" -t 2 ${@+"$@"} "$SRC" "$W/new.$EXT" || { fail "alacout exited with an error"; exit 1; }
"$BIN" --verify -t 2 "$SRC" "$W/new.$EXT" >/dev/null || fail "--verify"

if [ "${QUICK:-0}" = 0 ]; then
    "$BIN" -t 1 ${@+"$@"} "$SRC" "$W/one.$EXT"
    cmp -s "$W/new.$EXT" "$W/one.$EXT" || fail "output depends on the thread count"
    rm -f "$W/one.$EXT"
    "$BIN" -t 2 ${@+"$@"} "$W/new.$EXT" "$W/again.$EXT"
    [ "$(wc -c < "$W/again.$EXT")" -le "$(wc -c < "$W/new.$EXT")" ] || fail "second pass grew the file"
    rm -f "$W/again.$EXT"
fi

EDIT=(); [ "$EXT" = caf ] || EDIT=(-ignore_editlist 1)
probe() {
    ffprobe -v error ${EDIT[@]+"${EDIT[@]}"} -show_data_hash sha256 -show_entries \
        "packet=stream_index,pts,dts,duration,flags:stream=codec_name,extradata_hash,duration_ts,nb_frames,channels,channel_layout,sample_rate:stream_tags:format_tags" \
        -of compact "$1" 2>&1 | sed 's/ @ 0x[0-9a-f]*//g'
}
[ "$(probe "$SRC")" = "$(probe "$W/new.$EXT")" ] || fail "packets, cookie or tags changed"

# the whole track, edit list ignored
ffpcm() { ffmpeg -v warning ${EDIT[@]+"${EDIT[@]}"} -i "$1" -map 0:a -f s32le -c:a pcm_s32le -y "$2" 2>&1 | grep -v "^$" | sed 's/ @ 0x[0-9a-f]*//g' > "$3"; }
ffpcm "$SRC" "$W/a.pcm" "$W/a.log"; ffpcm "$W/new.$EXT" "$W/b.pcm" "$W/b.log"
[ -s "$W/a.pcm" ] || fail "ffmpeg decoded nothing"
cmp -s "$W/a.pcm" "$W/b.pcm" || fail "ffmpeg PCM differs"
cmp -s "$W/a.log" "$W/b.log" || fail "ffmpeg messages differ: $(head -1 "$W/b.log")"
rm -f "$W/a.pcm" "$W/b.pcm"
DEC=ffmpeg

if command -v afconvert >/dev/null 2>&1; then
    if afconvert -f caff -d LEI32 "$SRC" "$W/a.caf" 2>/dev/null; then
        afconvert -f caff -d LEI32 "$W/new.$EXT" "$W/b.caf" 2>/dev/null || fail "CoreAudio cannot decode the result"
        cmp -s "$W/a.caf" "$W/b.caf" || fail "CoreAudio PCM differs"
        DEC="$DEC+coreaudio"
    else
        DEC="$DEC (coreaudio refuses the original)"
    fi
fi

A=$(wc -c < "$SRC"); B=$(wc -c < "$W/new.$EXT")
[ $FAIL = 0 ] && awk -v n="$NAME" -v a="$A" -v b="$B" -v d="$DEC" 'BEGIN{printf "ok   %-24s %10d -> %10d %7.2f%%  %s\n", n, a, b, 100*(b/a-1), d}'
exit $FAIL
