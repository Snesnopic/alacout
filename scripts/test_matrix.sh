#!/usr/bin/env bash
# Builds ALAC files in every layout the library handles and checks each one with check_file.sh.
# Usage: scripts/test_matrix.sh [path/to/alacout] [real music file]
set -uo pipefail

BIN="${1:-build/bin/alacout}"; MUSIC="${2:-}"
[ -x "$BIN" ] || { echo "error: binary not found: $BIN" >&2; exit 1; }
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "$0")" && pwd)"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
mkdir "$W/f"
BROKEN=0

# without music: decaying chords plus a little noise, different in every channel
if [ -n "$MUSIC" ]; then
    ffmpeg -v error -i "$MUSIC" -map 0:a:0 -t 4 -c:a pcm_s32le "$W/st.wav" || exit 1
else
    ffmpeg -v error -f lavfi -i "aevalsrc='0.3*sin(2*PI*220*t)*exp(-mod(t,0.5)*4)+0.2*sin(2*PI*331*t)+0.02*(random(0)-0.5)|0.25*sin(2*PI*221*t)*exp(-mod(t,0.7)*3)+0.2*sin(2*PI*331*t+0.4)+0.02*(random(1)-0.5)':s=44100:d=4" \
        -c:a pcm_s32le "$W/st.wav" || exit 1
fi

enc() { # name, then ffmpeg options
    local out="$W/f/$1"; shift
    ffmpeg -v error -y -i "$W/st.wav" -c:a alac -metadata title="alacout test" "$@" "$out" || { echo "FAIL cannot create $out"; BROKEN=1; }
}
enc s16.m4a -sample_fmt s16p
enc s24.m4a -sample_fmt s32p
enc m16.m4a -ac 1 -sample_fmt s16p
enc m24.m4a -ac 1 -sample_fmt s32p
enc s16.mov -sample_fmt s16p
enc s24.caf -sample_fmt s32p
enc s16_96k.m4a -ar 96000 -sample_fmt s16p
enc s16_fast.m4a -sample_fmt s16p -movflags +faststart
enc s16_short.m4a -sample_fmt s16p -t 0.01
# levels held between full-scale steps: long zero runs followed by the largest residuals
ffmpeg -v error -f lavfi -i "aevalsrc='-lt(mod(n,3000),1500)+gte(mod(n,3000),2300)|-eq(mod(n,900),500)-between(mod(n,7000),4000,5200)+eq(mod(n,1100),700)':s=44100:d=2" \
    -c:a pcm_s32le "$W/step.wav" || exit 1
for c in 1 2; do
    ffmpeg -v error -y -i "$W/step.wav" -ac $c -c:a pcm_s32le "$W/step$c.wav" || BROKEN=1
    for f in s16p s32p; do
        ffmpeg -v error -y -i "$W/step$c.wav" -c:a alac -sample_fmt $f "$W/f/step${c}_$f.m4a" || BROKEN=1
    done
done
enc silence.m4a -af volume=0 -sample_fmt s16p
pan() { # every channel gets its own mix of the two sources
    case "$1" in 3.0) n=3;; 4.0) n=4;; 5.0) n=5;; 5.1) n=6;; "6.1(back)") n=7;; *) n=8;; esac
    for i in $(seq 0 $((n - 1))); do printf '%sc%d=0.%d*c0+0.%d*c1' "$([ "$i" = 0 ] || echo '|')" "$i" $((9 - i)) $((i + 1)); done
}
for l in 3.0 4.0 5.0 5.1 "6.1(back)" "7.1(wide)"; do
    enc "c${l%%(*}.m4a" -af "pan=$l|$(pan "$l")" -sample_fmt s16p
done
ffmpeg -v error -y -f lavfi -i "testsrc=s=160x120:d=4" -i "$W/st.wav" -c:v mpeg4 -c:a alac -sample_fmt s16p "$W/f/video.mov" || BROKEN=1

if command -v afconvert >/dev/null 2>&1; then
    ffmpeg -v error -i "$W/st.wav" -ac 1 -c:a pcm_s32le "$W/mono.wav"
    # alac/1 to alac/4 are 16, 20, 24 and 32 bit
    for d in 1 2 3 4; do
        for s in st mono; do
            afconvert -f m4af -d alac/$d "$W/$s.wav" "$W/f/ap_${s}_$d.m4a" || BROKEN=1
            afconvert -f caff -d alac/$d "$W/$s.wav" "$W/f/ap_${s}_$d.caf" || BROKEN=1
        done
        for s in 1 2; do
            afconvert -f caff -d alac/$d "$W/step$s.wav" "$W/f/ap_step${s}_$d.caf" || BROKEN=1
        done
    done
fi

LOG="$W/log"
find "$W/f" -type f | sort | xargs -P 2 -n 1 "$HERE/check_file.sh" "$BIN" | tee "$LOG"
WANT=$(find "$W/f" -type f | wc -l | tr -d ' ')
OK=$(grep -c "^ok" "$LOG")

# the checks must be able to fail
"$BIN" --verify "$W/f/s16.m4a" "$W/f/s16_fast.m4a" >/dev/null 2>&1 && { echo "FAIL --verify accepts different files"; OK=-1; }
for e in 1 2 4; do
    "$HERE/check_file.sh" "$BIN" "$W/f/s16.m4a" --effort $e || OK=-1
done
"$HERE/check_file.sh" "$BIN" "$W/f/s24.m4a" --max-order 8 || OK=-1
"$HERE/check_file.sh" "$BIN" "$W/f/s16.mov" --strip-padding || OK=-1

echo "$OK/$WANT files bit-exact"
[ "$OK" = "$WANT" ] && [ "$BROKEN" = 0 ]
